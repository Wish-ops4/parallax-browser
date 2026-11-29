/* parallax-torrent.cpp: the browser's BitTorrent daemon (TORRENT-PLAN.md).
 *
 * A resident elfldr payload: libtorrent, and an HTTP + JSON API on
 * 127.0.0.1 (9041, else 9042-9049) for the browser. It keeps downloading
 * and seeding when the browser is closed, and ends itself a minute after
 * there is nothing left to do (every torrent finished and not seeding, or
 * paused, or failed).
 *
 * Files, in /data/ps5webkit/torrent (world-writable: the payload runs as
 * root, the title as uid 1, GitHub issue 3):
 *   settings.json     the settings (POST /api/settings changes them)
 *   resume/<id>.resume  one per torrent, libtorrent's resume data with the
 *                     metadata; written through a temporary file
 *   torrents.json     the list as /api/torrents gives it, written every
 *                     15 s and at exit ("running": false), for the browser
 *                     to show while the daemon isn't running
 *   port              the API port, while it runs
 *   token             the API token (X-PS5WK-Token), made at first start
 *   torrent.lock      flock: one copy
 *   torrent.log       the log (torrent.log.1 before it); stdout is the
 *                     elfldr connection and gets the lines while it lasts
 *
 * On the Mac (the tests, port/webkit/test/torrent): --dir <folder> for the
 * state folder, --idle <seconds> for the wait before ending itself;
 * --debug logs every libtorrent alert (peers and trackers too).
 *
 * For development, files in the state folder (elfldr passes no arguments):
 *   debug        as --debug
 *
 * The LAN page (TORRENT-PLAN.md phase 5): GET / is a page for a phone or a
 * computer (lanpage.hpp), whose requests to the API carry the link
 * server's PIN instead of the token (X-PS5-PIN, or ?pin=). The link
 * server's files decide, in the folder above the state folder
 * (/data/ps5webkit; --data on the Mac): with push-off there at start, the
 * API listens on loopback only; push-pin.txt holds the PIN, read again when
 * it changes. Without a PIN (or with push-off made later) the LAN gets the
 * page and /api/status, nothing else, as /dlm on the link server. From the
 * LAN: no /api/quit, no adding by a path on the console, save paths only
 * in the download folder (the save_path setting) and folders in it, and
 * only the speed, seeding, games and notify settings. Five wrong PINs from
 * an address and it waits a minute; ten in a minute from the whole LAN and
 * every PIN is refused for five. A LAN request's body is only read once its
 * header has the PIN (http.hpp).
 * On the Mac only (the tests): --free-mb <n> for the free space every drive
 * has; the debug-app file holds the title ID of a game "in front".
 *
 * Space: a torrent that the drive can't hold the rest of (its free space
 * less 128 MiB kept free) is paused, with why as its error, until it is
 * resumed (checked again then, and every 10 s while it downloads).
 *
 * Games (TORRENT-PLAN.md phase 4): while another app or game runs in front
 * (sceLncUtilGetAppIdOfRunningBigApp, as tools/launcher's status; not the
 * browser), torrents slow down (the "games" setting: "slow", 1 MiB/s down,
 * 64 KiB/s up, 30 connections at most), pause ("pause") or carry on ("on").
 *
 * Notifications: a torrent that finishes downloading while the browser
 * isn't in front (closed, or a game running) is a PS5 notification
 * ("notify" setting, on by default); on the Mac a line in the notifications
 * file. Only a real download: not a recheck, nor a start with it done.
 *
 * The id of a torrent is its v1 info hash in hex, or the v2 one for a
 * v2-only torrent, as known when it was added: a v2 magnet link's torrent
 * that turns out to be hybrid keeps its v2 id.
 */
#include "http.hpp"
#include "json.hpp"
#include "lanpage.hpp"

#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/alert_types.hpp>
#include <libtorrent/announce_entry.hpp>
#include <libtorrent/error_code.hpp>
#include <libtorrent/ip_filter.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/posix_disk_io.hpp>
#include <libtorrent/read_resume_data.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/session_params.hpp>
#include <libtorrent/session_stats.hpp>
#include <libtorrent/settings_pack.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/torrent_status.hpp>
#include <libtorrent/version.hpp>
#include <libtorrent/write_resume_data.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysctl.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <malloc/malloc.h>
#else
#include <sys/user.h>
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

using pt::Json;

namespace {

const char* const kVersion = "1";
const int kApiFirst = 9041, kApiLast = 9049;

std::string gDir = "/data/ps5webkit/torrent";
int gIdleSeconds = 60;
long long gFakeFreeMB = -1; /* --free-mb (the Mac's tests) */
const long long kSpaceReserve = 128LL << 20; /* left free on the drive */
const char* const kBrowserTitle = "PPSA99207";
bool gDebug = false; /* --debug: every alert, peers and trackers too, into the log */
std::string gDataDir; /* the link server's files (push-off, push-pin.txt): gDir's parent, or --data */

/* ---- the log ---------------------------------------------------------- */

FILE* gLog;
bool gEcho = true;
bool gEchoTag = true; /* "[torrent] " on stdout; not when the browser started it */
const long kLogMax = 2 * 1024 * 1024;

/* Started by the browser (wpe-ps5's run_task_elf): elfldr's socket is
 * stdin too, and the line "PS5WK-LAUNCH <version> <task> 0 <argument>"
 * follows the ELF on it. Read before the first output; the browser's
 * relay puts its own "[<task>]" in front of each line then. */
void readLaunchHeader()
{
    struct stat st;
    if (fstat(0, &st) != 0 || !S_ISSOCK(st.st_mode))
        return;
    pollfd p { 0, POLLIN, 0 };
    if (poll(&p, 1, 300) != 1)
        return;
    char line[512];
    size_t n = 0;
    while (n + 1 < sizeof line) {
        ssize_t got = recv(0, line + n, 1, MSG_DONTWAIT);
        if (got != 1 || line[n] == '\n')
            break;
        n++;
    }
    line[n] = 0;
    if (!strncmp(line, "PS5WK-LAUNCH ", 13))
        gEchoTag = false;
}

void openLog()
{
    std::string path = gDir + "/torrent.log";
    struct stat st;
    if (stat(path.c_str(), &st) == 0 && st.st_size > kLogMax)
        rename(path.c_str(), (path + ".1").c_str());
    gLog = fopen(path.c_str(), "a");
    if (gLog)
        fchmod(fileno(gLog), 0666);
}

void say(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void say(const char* fmt, ...)
{
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    char stamp[32];
    time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &tm);
    if (gLog) {
        fprintf(gLog, "%s %s\n", stamp, msg);
        fflush(gLog);
        if (ftell(gLog) > kLogMax) {
            fclose(gLog);
            openLog();
        }
    }
    if (gEcho) {
        /* stdout is elfldr's socket on the PS5: never block on it, and stop
         * once the sender has gone. Anything else (the Mac): write(). The
         * browser's relay tags the lines itself (gEchoTag off). */
        std::string line = std::string(gEchoTag ? "[torrent] " : "") + msg + "\n";
        ssize_t n = send(1, line.data(), line.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n < 0 && errno == ENOTSOCK)
            n = write(1, line.data(), line.size());
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
            gEcho = false;
    }
}

/* ---- files ------------------------------------------------------------- */

bool makeDir(const std::string& path)
{
    if (mkdir(path.c_str(), 0777) == 0 || errno == EEXIST) {
        chmod(path.c_str(), 0777);
        struct stat st;
        return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    }
    return false;
}

/* mkdir -p, every new folder 0777. */
bool makeDirs(const std::string& path)
{
    for (size_t at = 1; at <= path.size(); at++) {
        if (at == path.size() || path[at] == '/') {
            std::string part = path.substr(0, at);
            struct stat st;
            if (stat(part.c_str(), &st) == 0) {
                if (!S_ISDIR(st.st_mode))
                    return false;
                continue;
            }
            if (mkdir(part.c_str(), 0777) != 0 && errno != EEXIST)
                return false;
            chmod(part.c_str(), 0777);
        }
    }
    return true;
}

bool readFile(const std::string& path, std::vector<char>& out, size_t max = 64 * 1024 * 1024)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return out.size() <= max;
}

bool readText(const std::string& path, std::string& out)
{
    std::vector<char> data;
    if (!readFile(path, data, 1024 * 1024))
        return false;
    out.assign(data.begin(), data.end());
    return true;
}

/* Through a temporary file and a rename: a crash in the middle leaves the
 * old one. */
bool writeFile(const std::string& path, const char* data, size_t size, mode_t mode = 0666)
{
    std::string tmp = path + ".tmp";
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0)
        return false;
    size_t done = 0;
    while (done < size) {
        ssize_t n = write(fd, data + done, size - done);
        if (n <= 0) {
            close(fd);
            unlink(tmp.c_str());
            return false;
        }
        done += size_t(n);
    }
    fchmod(fd, mode);
    fsync(fd);
    close(fd);
    return rename(tmp.c_str(), path.c_str()) == 0;
}

bool writeText(const std::string& path, const std::string& s, mode_t mode = 0666)
{
    return writeFile(path, s.data(), s.size(), mode);
}

/* ---- small things ------------------------------------------------------- */

/* The resident size now (MB) and the threads, or -1. Not getrusage()'s
 * ru_maxrss: on the PS5 that starts with what elfldr had (15 to 163 MB at
 * the spike's starts). From kern.proc.pid as apps/child does; the console's
 * kinfo_proc may be bigger than the SDK's, so its size is asked first. */
double memoryMB(int* threads = nullptr)
{
    if (threads)
        *threads = -1;
#ifdef __APPLE__
    thread_act_array_t list;
    mach_msg_type_number_t n = 0;
    if (threads && task_threads(mach_task_self(), &list, &n) == KERN_SUCCESS) {
        *threads = int(n);
        for (mach_msg_type_number_t i = 0; i < n; i++)
            mach_port_deallocate(mach_task_self(), list[i]);
        vm_deallocate(mach_task_self(), vm_address_t(list), n * sizeof(list[0]));
    }
    mach_task_basic_info_data_t info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) != KERN_SUCCESS)
        return -1;
    return double(info.resident_size) / 1048576.0;
#else
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, int(getpid()) };
    size_t size = 0;
    if (sysctl(mib, 4, nullptr, &size, nullptr, 0) != 0 || size < sizeof(struct kinfo_proc))
        return -1;
    size += 4096;
    std::vector<char> buf(size);
    if (sysctl(mib, 4, buf.data(), &size, nullptr, 0) != 0 || size < sizeof(struct kinfo_proc))
        return -1;
    const auto* k = reinterpret_cast<const struct kinfo_proc*>(buf.data());
    if (threads)
        *threads = k->ki_numthreads;
    return double(k->ki_rssize) * double(getpagesize()) / 1048576.0;
#endif
}

/* The heap in use (MB), or -1: what was allocated and not freed, whenever
 * the allocator hands pages back. The leak figure; memoryMB() is what the
 * system sees. On the PS5, Sony's malloc_stats_fast (libSceLibcInternal;
 * FreeBSD's mallctl isn't exported), weak so the payload loads either way. */
#ifndef __APPLE__
struct SceLibcMallocManagedSize {
    unsigned short size; /* of this struct */
    unsigned short version; /* 1 */
    unsigned int reserved;
    size_t maxSystemSize, currentSystemSize, maxInuseSize, currentInuseSize;
};
extern "C" int malloc_stats_fast(SceLibcMallocManagedSize*) __attribute__((weak));
#endif
double heapMB()
{
#ifdef __APPLE__
    /* Counts malloc's free caches too (16 MB where heap(1) found 2 MB):
     * the Mac tests use heap(1) and leaks(1) instead. */
    malloc_statistics_t st;
    malloc_zone_statistics(nullptr, &st);
    return double(st.size_in_use) / 1048576.0;
#else
    if (!malloc_stats_fast)
        return -1;
    SceLibcMallocManagedSize m {};
    m.size = sizeof m;
    m.version = 1;
    if (malloc_stats_fast(&m) != 0)
        return -1;
    return double(m.currentInuseSize) / 1048576.0;
#endif
}

int openFds()
{
    int n = 0;
    for (int fd = 0; fd < 4096; fd++) {
        if (fcntl(fd, F_GETFD) != -1)
            n++;
    }
    return n;
}

std::string randomHex(size_t bytes)
{
    std::vector<unsigned char> b(bytes);
    arc4random_buf(b.data(), b.size());
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (unsigned char c : b) {
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

bool decodeBase64(const std::string& in, std::vector<char>& out)
{
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+' || c == '-') return 62;
        if (c == '/' || c == '_') return 63;
        return -1;
    };
    out.clear();
    unsigned acc = 0;
    int bits = 0;
    for (char c : in) {
        if (c == '=' || c == '\r' || c == '\n' || c == ' ')
            continue;
        int v = val(c);
        if (v < 0)
            return false;
        acc = ((acc << 6) | unsigned(v)) & 0xffffff;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(char((acc >> bits) & 0xff));
        }
    }
    return !out.empty();
}

bool sameSecret(const std::string& a, const std::string& b)
{
    if (a.size() != b.size() || a.empty())
        return false;
    unsigned char d = 0;
    for (size_t i = 0; i < a.size(); i++)
        d |= (unsigned char)(a[i] ^ b[i]);
    return d == 0;
}

template<class Hash> std::string hexOf(const Hash& h)
{
    std::ostringstream s;
    s << h;
    return s.str();
}

std::string idFor(const lt::info_hash_t& ih)
{
    return ih.has_v1() ? hexOf(ih.v1) : hexOf(ih.v2);
}

/* id is one of the torrent's hashes. */
bool hasId(const lt::info_hash_t& ih, const std::string& id)
{
    return (ih.has_v1() && hexOf(ih.v1) == id) || (ih.has_v2() && hexOf(ih.v2) == id);
}

bool isId(const std::string& s)
{
    if (s.size() != 40 && s.size() != 64)
        return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return false;
    }
    return true;
}

/* An absolute folder without "." or ".." parts. */
bool goodSavePath(const std::string& p)
{
    if (p.empty() || p[0] != '/' || p.size() > 1024 || p.find('\0') != std::string::npos)
        return false;
    size_t at = 0;
    while (at < p.size()) {
        size_t e = p.find('/', at + 1);
        if (e == std::string::npos)
            e = p.size();
        std::string part = p.substr(at + 1, e - at - 1);
        if (part == "." || part == "..")
            return false;
        at = e;
    }
    return true;
}

Json fail(const std::string& why)
{
    return Json::object().set("error", why);
}

pt::Response reply(int status, const Json& body)
{
    return { status, body.dump() };
}

bool isPaused(const lt::torrent_status& st) { return bool(st.flags & lt::torrent_flags::paused); }
bool isManaged(const lt::torrent_status& st) { return bool(st.flags & lt::torrent_flags::auto_managed); }
/* Paused by hand, or stopped seeding: libtorrent's queue won't start it. */
bool isStopped(const lt::torrent_status& st) { return isPaused(st) && !isManaged(st); }

/* ---- settings ---------------------------------------------------------- */

int randomPeerPort();

struct Settings {
    int peerPort = 0;
    long long downloadLimit = 0, uploadLimit = 0; /* bytes/s, 0: none */
    int activeDownloads = 3, activeSeeds = 5;
    int maxConnections = 200;
    bool seed = true;
    double seedRatio = 1.0;    /* 0: no limit */
    int seedMinutes = 24 * 60; /* 0: no limit */
    bool dht = true, lsd = true, upnp = true, utp = true;
    std::string encryption = "enabled"; /* enabled, forced, disabled */
    std::string games = "slow";         /* while a game runs: slow, pause, on */
    bool notify = true;                 /* a notification when one finishes, the browser not in front */
    std::string savePath;               /* "" until set: gDir/dl */

    Json toJson() const
    {
        return Json::object()
            .set("peer_port", peerPort)
            .set("download_limit", downloadLimit)
            .set("upload_limit", uploadLimit)
            .set("active_downloads", activeDownloads)
            .set("active_seeds", activeSeeds)
            .set("max_connections", maxConnections)
            .set("seed", seed)
            .set("seed_ratio", seedRatio)
            .set("seed_minutes", seedMinutes)
            .set("dht", dht)
            .set("lsd", lsd)
            .set("upnp", upnp)
            .set("utp", utp)
            .set("encryption", encryption)
            .set("games", games)
            .set("notify", notify)
            .set("save_path", savePath);
    }

    /* Takes the members of j that are there; nothing changes if one is
     * wrong (false, and why). */
    bool apply(const Json& j, std::string& why)
    {
        if (!j.isObject()) {
            why = "settings must be a JSON object";
            return false;
        }
        Settings s = *this;
        for (auto& kv : j.members()) {
            const std::string& k = kv.first;
            const Json& v = kv.second;
            auto whole = [&](long long lo, long long hi, long long& out) {
                if (!v.isNumber() || v.number() != std::floor(v.number()) || v.number() < double(lo) || v.number() > double(hi)) {
                    why = k + " must be a whole number from " + std::to_string(lo) + " to " + std::to_string(hi);
                    return false;
                }
                out = (long long)v.number();
                return true;
            };
            auto boolean = [&](bool& out) {
                if (!v.isBool()) {
                    why = k + " must be true or false";
                    return false;
                }
                out = v.boolean();
                return true;
            };
            long long n = 0;
            bool ok = true;
            if (k == "peer_port") {
                /* 0: a new one at random (the browser's "the one it picked"
                 * after one was set by hand) */
                if ((ok = (v.isNumber() && v.number() == 0) || whole(1025, 65535, n)))
                    s.peerPort = n ? int(n) : randomPeerPort();
            } else if (k == "download_limit") {
                if ((ok = whole(0, 1LL << 31, n)))
                    s.downloadLimit = n;
            } else if (k == "upload_limit") {
                if ((ok = whole(0, 1LL << 31, n)))
                    s.uploadLimit = n;
            } else if (k == "active_downloads") {
                if ((ok = whole(1, 100, n)))
                    s.activeDownloads = int(n);
            } else if (k == "active_seeds") {
                if ((ok = whole(0, 100, n)))
                    s.activeSeeds = int(n);
            } else if (k == "max_connections") {
                if ((ok = whole(10, 1000, n)))
                    s.maxConnections = int(n);
            } else if (k == "seed") {
                ok = boolean(s.seed);
            } else if (k == "seed_ratio") {
                ok = v.isNumber() && v.number() >= 0 && v.number() <= 1000;
                if (ok)
                    s.seedRatio = v.number();
                else
                    why = "seed_ratio must be a number from 0 (no limit) to 1000";
            } else if (k == "seed_minutes") {
                if ((ok = whole(0, 60 * 24 * 365, n)))
                    s.seedMinutes = int(n);
            } else if (k == "dht") {
                ok = boolean(s.dht);
            } else if (k == "lsd") {
                ok = boolean(s.lsd);
            } else if (k == "upnp") {
                ok = boolean(s.upnp);
            } else if (k == "utp") {
                ok = boolean(s.utp);
            } else if (k == "encryption") {
                ok = v.isString() && (v.string() == "enabled" || v.string() == "forced" || v.string() == "disabled");
                if (ok)
                    s.encryption = v.string();
                else
                    why = "encryption must be \"enabled\", \"forced\" or \"disabled\"";
            } else if (k == "games") {
                ok = v.isString() && (v.string() == "slow" || v.string() == "pause" || v.string() == "on");
                if (ok)
                    s.games = v.string();
                else
                    why = "games must be \"slow\", \"pause\" or \"on\"";
            } else if (k == "notify") {
                ok = boolean(s.notify);
            } else if (k == "save_path") {
                ok = v.isString() && goodSavePath(v.string());
                if (ok)
                    s.savePath = v.string();
                else
                    why = "save_path must be an absolute folder";
            } else {
                ok = false;
                why = "unknown setting \"" + k + "\"";
            }
            if (!ok)
                return false;
        }
        *this = s;
        return true;
    }

    lt::settings_pack pack() const
    {
        lt::settings_pack p;
        p.set_str(lt::settings_pack::listen_interfaces, "0.0.0.0:" + std::to_string(peerPort));
        /* The port must stay the same (UPnP, a port forwarded by hand), but
         * if it's busy the next ones are better than none: the log says. */
        p.set_int(lt::settings_pack::max_retry_port_bind, 10);
        p.set_str(lt::settings_pack::user_agent, std::string("Parallax-torrent/") + kVersion + " libtorrent/" LIBTORRENT_VERSION);
        lt::alert_category_t mask = lt::alert_category::error | lt::alert_category::status | lt::alert_category::storage
            | lt::alert_category::port_mapping | lt::alert_category::performance_warning;
        if (gDebug)
            mask |= lt::alert_category::connect | lt::alert_category::peer | lt::alert_category::tracker;
        p.set_int(lt::settings_pack::alert_mask, mask);
        p.set_bool(lt::settings_pack::enable_dht, dht);
        p.set_bool(lt::settings_pack::enable_lsd, lsd);
        p.set_bool(lt::settings_pack::enable_upnp, upnp);
        p.set_bool(lt::settings_pack::enable_natpmp, upnp);
        p.set_bool(lt::settings_pack::enable_outgoing_utp, utp);
        p.set_bool(lt::settings_pack::enable_incoming_utp, utp);
        p.set_int(lt::settings_pack::connections_limit, maxConnections);
        p.set_int(lt::settings_pack::download_rate_limit, int(std::min<long long>(downloadLimit, 0x7fffffff)));
        p.set_int(lt::settings_pack::upload_rate_limit, int(std::min<long long>(uploadLimit, 0x7fffffff)));
        p.set_int(lt::settings_pack::active_downloads, activeDownloads);
        p.set_int(lt::settings_pack::active_seeds, activeSeeds);
        int enc = encryption == "forced" ? lt::settings_pack::pe_forced
            : encryption == "disabled"   ? lt::settings_pack::pe_disabled
                                         : lt::settings_pack::pe_enabled;
        p.set_int(lt::settings_pack::out_enc_policy, enc);
        p.set_int(lt::settings_pack::in_enc_policy, enc);
        p.set_int(lt::settings_pack::allowed_enc_level, lt::settings_pack::pe_both);
        /* Writes through pwrite, never a mapping of the file (the PS5
         * refuses mappings of big files: "Cannot allocate memory"). The
         * posix disk I/O does that anyway; this covers the default one. */
        p.set_int(lt::settings_pack::disk_write_mode, lt::settings_pack::always_pwrite);
        /* Web seed requests are buffered whole: 16 MiB each by default, and
         * the spike's peak memory went from 32 to 163 MB with two web
         * seeds. */
        p.set_int(lt::settings_pack::urlseed_max_request_bytes, 2 * 1024 * 1024);
        return p;
    }
};

/* The peer port: random in 20000-60000 at first start (not the 6881-6889
 * every client uses, and not PS5 Backup Center's 52370-52373). */
int randomPeerPort()
{
    int p;
    do {
        uint32_t r;
        arc4random_buf(&r, sizeof r);
        p = 20000 + int(r % 40001);
    } while (p >= 52370 && p <= 52373);
    return p;
}

/* ---- the daemon --------------------------------------------------------- */

struct Entry {
    lt::torrent_handle handle;
    /* Resumed by hand after its seeding limit: the limit counts from then
     * (until the daemon restarts). */
    std::int64_t uploadBase = 0;
    std::int64_t seedSecondsBase = 0;
    /* Paused by us, and why (no space): the row's error until resumed. */
    std::string note;
    bool notified = false;     /* the "finished" notification went (this run) */
    bool pauseAfterCheck = false; /* checked while paused: paused again after */
};

/* Free bytes for a non-root user on the drive that holds path (its nearest
 * folder that exists), or -1. */
long long freeBytes(std::string path)
{
    if (gFakeFreeMB >= 0)
        return gFakeFreeMB << 20;
    struct statvfs v;
    while (!path.empty()) {
        if (statvfs(path.c_str(), &v) == 0)
            return (long long)v.f_bavail * (long long)v.f_frsize;
        size_t slash = path.find_last_of('/');
        if (slash == std::string::npos || slash == 0)
            break;
        path.resize(slash);
    }
    return -1;
}

std::string megabytes(long long bytes)
{
    char text[32];
    if (bytes >= (10LL << 30))
        snprintf(text, sizeof text, "%.0f GB", double(bytes) / double(1LL << 30));
    else if (bytes >= (1LL << 30))
        snprintf(text, sizeof text, "%.1f GB", double(bytes) / double(1LL << 30));
    else
        snprintf(text, sizeof text, "%.0f MB", double(bytes) / double(1LL << 20));
    return text;
}

/* ---- the app in front ----------------------------------------------------- */

#ifndef __APPLE__
extern "C" int sceLncUtilGetAppIdOfRunningBigApp(void) __attribute__((weak));
extern "C" int sceLncUtilGetAppTitleId(uint32_t appId, char* titleId) __attribute__((weak));
#endif

/* A thread of its own (a system call that hangs can't stop the daemon):
 * every 10 s, the title ID of the big app running, if it isn't the browser. */
class GameWatch {
public:
    void start()
    {
        std::shared_ptr<State> state = m_state; /* the thread's own reference: it may outlive the daemon at exit */
        std::string debugApp = gDir + "/debug-app"; /* the thread's own: no globals after main returns */
        std::thread([state, debugApp] {
            while (!state->quit) {
                std::string app = look(debugApp);
                {
                    std::lock_guard<std::mutex> g(state->lock);
                    state->app = app;
                }
                for (int i = 0; i < 20 && !state->quit; i++)
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
        }).detach();
    }
    void quit() { m_state->quit = true; }
    /* the app in front that isn't the browser ("" none) */
    std::string game()
    {
        std::lock_guard<std::mutex> g(m_state->lock);
        return m_state->app == kBrowserTitle ? "" : m_state->app;
    }
    bool browserInFront()
    {
        std::lock_guard<std::mutex> g(m_state->lock);
        return m_state->app == kBrowserTitle;
    }

private:
    struct State {
        std::mutex lock;
        std::string app; /* the title ID in front, "" none */
        std::atomic<bool> quit { false };
    };
    static std::string look(const std::string& debugApp)
    {
#ifdef __APPLE__
        std::string text;
        std::ifstream f(debugApp);
        std::getline(f, text);
        return text;
#else
        (void)debugApp;
        if (!sceLncUtilGetAppIdOfRunningBigApp || !sceLncUtilGetAppTitleId)
            return "";
        int app = sceLncUtilGetAppIdOfRunningBigApp();
        if (app <= 0)
            return "";
        char id[32] = "";
        if (sceLncUtilGetAppTitleId(uint32_t(app), id) != 0 || !id[0])
            snprintf(id, sizeof id, "app 0x%x", app);
        id[sizeof id - 1] = 0;
        return id;
#endif
    }
    std::shared_ptr<State> m_state = std::make_shared<State>();
};

/* A notification on the TV (the system's popup); on the Mac a line in
 * gDir/notifications, for the tests. */
#ifndef __APPLE__
struct NotifyRequest {
    char unused[45];
    char message[3075];
};
extern "C" int sceKernelSendNotificationRequest(int, NotifyRequest*, size_t, int) __attribute__((weak));
#endif
static void notifyTV(const std::string& message)
{
    say("notification: %s", message.c_str());
#ifdef __APPLE__
    std::ofstream(gDir + "/notifications", std::ios::app) << message << "\n";
#else
    if (!sceKernelSendNotificationRequest)
        return;
    NotifyRequest req;
    memset(&req, 0, sizeof req);
    snprintf(req.message, sizeof req.message, "%s", message.c_str());
    sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
#endif
}

/* "4.49 GB", "312 MB" */
static std::string sizeText(long long bytes)
{
    char text[32];
    if (bytes >= 1000LL * 1000 * 1000)
        snprintf(text, sizeof text, "%.2f GB", double(bytes) / 1e9);
    else if (bytes >= 1000LL * 1000)
        snprintf(text, sizeof text, "%.0f MB", double(bytes) / 1e6);
    else
        snprintf(text, sizeof text, "%.0f KB", double(bytes) / 1e3);
    return text;
}

/* The link server's rules for the LAN (push-off, push-pin.txt). */
struct Lan {
    bool listening = false; /* on every address (no push-off at start) */
    bool off = false;       /* push-off now */
    std::string pin;        /* "" none */
    std::chrono::steady_clock::time_point checked {};
    struct Tries {
        int wrong = 0;
        std::chrono::steady_clock::time_point until {};
    };
    std::map<std::string, Tries> tries; /* by address */
    /* Every address together: a device can have many. */
    int wrongNow = 0;
    std::chrono::steady_clock::time_point wrongSince {}, allUntil {};

    void refresh()
    {
        auto now = std::chrono::steady_clock::now();
        if (now - checked < std::chrono::seconds(2) && checked.time_since_epoch().count())
            return;
        checked = now;
        struct stat st;
        off = stat((gDataDir + "/push-off").c_str(), &st) == 0;
        /* Read each time (every 2 s at most): a stamp can miss a change. */
        std::string text;
        std::ifstream f(gDataDir + "/push-pin.txt");
        std::getline(f, text);
        size_t a = text.find_first_not_of(" \t\r\n"), b = text.find_last_not_of(" \t\r\n");
        pin = a == std::string::npos ? "" : text.substr(a, b - a + 1);
    }
};

/* A save path the LAN may give: the download folder or one in it, no "..". */
bool lanSavePath(const std::string& p, std::string folder)
{
    while (folder.size() > 1 && folder.back() == '/')
        folder.pop_back();
    bool inside = p == folder || p == folder + "/" || p.compare(0, folder.size() + 1, folder + "/") == 0;
    return !folder.empty() && inside && p.find("/../") == std::string::npos && (p.size() < 3 || p.compare(p.size() - 3, 3, "/..") != 0)
        && p.find("/./") == std::string::npos && (p.size() < 2 || p.compare(p.size() - 2, 2, "/.") != 0) && p.size() < 900;
}

volatile sig_atomic_t gSignal = 0;
void onSignal(int sig) { gSignal = sig; }

class Daemon {
public:
    int run();

private:
    void stop(const std::string& why)
    {
        if (m_stopWhy.empty())
            m_stopWhy = why;
    }
    bool loadSettings();
    bool saveSettings();
    bool loadToken();
    void loadResumeFiles();
    void handleAlerts();
    void handleAlert(lt::alert*);
    void tick();
    void shutdown();
    void saveResume(const lt::torrent_handle& h, lt::resume_data_flags_t extra = {});
    std::string resumePath(const std::string& id) const { return gDir + "/resume/" + id + ".resume"; }
    const std::string* idOf(const lt::torrent_handle& h) const
    {
        auto it = m_ids.find(h);
        return it == m_ids.end() ? nullptr : &it->second;
    }
    std::vector<lt::torrent_status> statuses() const
    {
        /* query_torrent_file: a weak pointer to the torrent's metadata (no
         * copy), for the file count, the path and the file in an error. */
        return m_session->get_torrent_status([](const lt::torrent_status&) { return true; },
            lt::torrent_handle::query_name | lt::torrent_handle::query_save_path | lt::torrent_handle::query_torrent_file);
    }
    Json rowFor(const lt::torrent_status& st, const std::string& id) const;
    void checkSpace(const std::vector<lt::torrent_status>& all);
    void applySettings();
    void watchGame();
    Json torrentList() const;
    void writeSnapshot(bool running);
    static bool hasWork(const std::vector<lt::torrent_status>&);

    pt::Response handle(const pt::Request&);
    /* From the LAN: the PIN; "" and authorized, or why not. */
    std::string lanAuthorize(const pt::Request&, bool& authorized);
    bool gate(const pt::Request&, pt::Response&);
    pt::Response apiStatus(bool full);
    pt::Response apiAdd(const Json&);
    pt::Response apiTorrent(const std::string& id);
    pt::Response apiAction(const std::string& id, const std::string& action, const Json&);
    pt::Response apiSettings(const Json&);

    Settings m_settings;
    std::string m_token;
    std::unique_ptr<lt::session> m_session;
    pt::HttpServer m_http;
    std::map<std::string, Entry> m_torrents;
    std::unordered_map<lt::torrent_handle, std::string> m_ids;
    int m_pendingSaves = 0;
    int m_listenPort = 0;
    long long m_dhtNodes = -1;
    int m_dhtNodesIdx = -1;
    std::string m_stopWhy;
    time_t m_started = 0;
    long m_ticks = 0;
    std::chrono::steady_clock::time_point m_idleSince {};
    bool m_idle = false;
    std::string m_lastSnapshot;
    GameWatch m_gameWatch;
    Lan m_lan;
    std::string m_game;       /* what applySettings last saw: "" none */
    bool m_gamePaused = false; /* the session, for a game */
    bool m_checkSpace = false; /* at the next tick (a resume, metadata) */
};

/* The settings, less while a game runs (games: slow). */
void Daemon::applySettings()
{
    lt::settings_pack p = m_settings.pack();
    if (!m_game.empty() && m_settings.games == "slow") {
        auto cap = [](long long user, long long most) { return int(user > 0 && user < most ? user : most); };
        p.set_int(lt::settings_pack::download_rate_limit, cap(m_settings.downloadLimit, 1LL << 20));
        p.set_int(lt::settings_pack::upload_rate_limit, cap(m_settings.uploadLimit, 64LL << 10));
        p.set_int(lt::settings_pack::connections_limit, std::min(m_settings.maxConnections, 30));
    }
    m_session->apply_settings(p);
    bool pause = !m_game.empty() && m_settings.games == "pause";
    if (pause != m_gamePaused) {
        m_gamePaused = pause;
        if (pause)
            m_session->pause();
        else
            m_session->resume();
    }
}

/* Each tick: what GameWatch saw, applied when it changed. */
void Daemon::watchGame()
{
    std::string game = m_gameWatch.game();
    if (game == m_game)
        return;
    std::string was = m_game;
    m_game = game;
    if (!game.empty())
        say("%s is running: %s", game.c_str(), m_settings.games == "slow" ? "torrents slow down" : m_settings.games == "pause" ? "torrents pause" : "torrents carry on (the games setting)");
    else
        say("%s has ended: torrents at full speed again", was.c_str());
    applySettings();
}

/* Downloading torrents the drive can't hold the rest of: paused, with why. */
void Daemon::checkSpace(const std::vector<lt::torrent_status>& all)
{
    /* by drive (one statvfs each): the torrents on one share its free space,
     * each one's rest taken off for the ones after it */
    std::map<std::string, long long> freeOn;
    for (auto& st : all) {
        if (st.errc || isStopped(st) || st.is_finished || !st.has_metadata)
            continue;
        long long need = st.total_wanted - st.total_wanted_done;
        if (need <= 0)
            continue;
        std::string drive = st.save_path;
        struct stat sb;
        for (std::string p = st.save_path; !p.empty();) { /* its nearest folder that's there */
            if (stat(p.c_str(), &sb) == 0) {
                drive = "dev " + std::to_string((long long)sb.st_dev);
                break;
            }
            size_t slash = p.find_last_of('/');
            if (slash == std::string::npos || p == "/")
                break;
            p = slash ? p.substr(0, slash) : "/";
        }
        auto f = freeOn.find(drive);
        long long& free = f != freeOn.end() ? f->second : (freeOn[drive] = freeBytes(st.save_path));
        if (free < 0)
            continue;
        if (free - kSpaceReserve >= need) {
            free -= need;
            continue;
        }
        const std::string* id = idOf(st.handle);
        if (!id)
            continue;
        Entry& e = m_torrents[*id];
        e.note = "Not enough space: it needs " + megabytes(need) + " more, the drive has " + megabytes(std::max(0LL, free)) + " free";
        say("%s: paused: %s", st.name.c_str(), e.note.c_str());
        st.handle.unset_flags(lt::torrent_flags::auto_managed);
        st.handle.pause(lt::torrent_handle::graceful_pause);
    }
}

bool Daemon::loadSettings()
{
    std::string text, why;
    Json j;
    std::string path = gDir + "/settings.json";
    if (readText(path, text)) {
        if (!Json::parse(text, j, why) || !j.isObject()) {
            say("settings.json: %s: using the defaults", why.empty() ? "not an object" : why.c_str());
        } else {
            /* One at a time: a key this version doesn't know (a newer
             * one's), or a bad value, loses only that setting. */
            for (auto& kv : j.members()) {
                if (!m_settings.apply(Json::object().set(kv.first, kv.second), why))
                    say("settings.json: %s: left out", why.c_str());
            }
        }
    }
    if (m_settings.peerPort == 0) {
        m_settings.peerPort = randomPeerPort();
        say("peer port %d, picked at random for this console", m_settings.peerPort);
    }
    if (m_settings.savePath.empty())
        m_settings.savePath = gDir + "/dl";
    return saveSettings();
}

bool Daemon::saveSettings()
{
    if (!writeText(gDir + "/settings.json", m_settings.toJson().dump() + "\n")) {
        say("can't write settings.json: %s", strerror(errno));
        return false;
    }
    return true;
}

bool Daemon::loadToken()
{
    std::string path = gDir + "/token", text;
    if (readText(path, text)) {
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
            text.pop_back();
        if (text.size() == 32 && text.find_first_not_of("0123456789abcdef") == std::string::npos) {
            m_token = text;
            return true;
        }
        say("token: not 32 hex digits, making a new one");
    }
    m_token = randomHex(16);
    /* The browser (uid 1) reads it; a web page can't. */
    if (!writeText(path, m_token + "\n", 0644)) {
        say("can't write the token: %s", strerror(errno));
        return false;
    }
    return true;
}

void Daemon::saveResume(const lt::torrent_handle& h, lt::resume_data_flags_t extra)
{
    if (!h.is_valid())
        return;
    h.save_resume_data(lt::torrent_handle::save_info_dict | extra);
    m_pendingSaves++;
}

void Daemon::loadResumeFiles()
{
    std::string dir = gDir + "/resume";
    DIR* d = opendir(dir.c_str());
    if (!d)
        return;
    std::vector<std::string> names;
    while (dirent* e = readdir(d)) {
        std::string n = e->d_name;
        if (n.size() > 7 && n.compare(n.size() - 7, 7, ".resume") == 0)
            names.push_back(n);
        else if (n.size() > 4 && n.compare(n.size() - 4, 4, ".tmp") == 0)
            unlink((dir + "/" + n).c_str()); /* a write that didn't finish */
    }
    closedir(d);
    std::sort(names.begin(), names.end());
    for (auto& n : names) {
        std::string id = n.substr(0, n.size() - 7), path = dir + "/" + n;
        std::vector<char> buf;
        lt::error_code ec;
        lt::add_torrent_params p;
        if (isId(id) && readFile(path, buf))
            p = lt::read_resume_data(buf, ec);
        else
            ec = lt::errors::make_error_code(lt::errors::invalid_file_tag);
        /* Either hash: a v2 magnet link's torrent keeps its v2 id once its
         * metadata shows it's hybrid. */
        if (!ec && !hasId(p.ti ? p.ti->info_hashes() : p.info_hashes, id) && !hasId(p.info_hashes, id))
            ec = lt::errors::make_error_code(lt::errors::mismatching_info_hash);
        lt::torrent_handle h;
        if (!ec)
            h = m_session->add_torrent(std::move(p), ec);
        if (ec) {
            say("resume/%s: %s: kept as %s.broken", n.c_str(), ec.message().c_str(), n.c_str());
            rename(path.c_str(), (path + ".broken").c_str());
            continue;
        }
        m_torrents[id].handle = h;
        m_ids[h] = id;
    }
    if (!names.empty())
        say("%zu torrent(s) from resume/", m_torrents.size());
}

std::string stateOf(const lt::torrent_status& st)
{
    if (st.errc)
        return "error";
    if (isStopped(st))
        return st.is_finished ? "finished" : "paused";
    if (st.state == lt::torrent_status::checking_files || st.state == lt::torrent_status::checking_resume_data)
        return "checking";
    if (isPaused(st))
        return "queued";
    switch (st.state) {
    case lt::torrent_status::downloading_metadata: return "metadata";
    case lt::torrent_status::downloading: return "downloading";
    case lt::torrent_status::finished:
    case lt::torrent_status::seeding: return "seeding";
    default: return "checking";
    }
}

Json Daemon::rowFor(const lt::torrent_status& st, const std::string& id) const
{
    std::int64_t size = st.has_metadata ? st.total_wanted : 0;
    std::int64_t done = st.total_wanted_done;
    double eta = -1;
    if (!isPaused(st) && st.download_payload_rate > 0 && size > done)
        eta = std::ceil(double(size - done) / st.download_payload_rate);
    std::string error;
    if (st.errc) {
        error = st.errc.message();
        if (st.error_file >= lt::file_index_t(0) && st.has_metadata) {
            if (auto ti = st.torrent_file.lock())
                error += ": " + ti->files().file_path(st.error_file);
        }
    }
    if (error.empty() && isStopped(st)) {
        auto e = m_torrents.find(id);
        if (e != m_torrents.end())
            error = e->second.note;
    }
    double ratio = done > 0 ? double(st.all_time_upload) / double(done) : 0;
    /* What the browser hands to its jobs: the one file, or the torrent's
     * folder (its files' first path component). "" until the metadata. */
    int files = 0;
    std::string path;
    if (st.has_metadata) {
        if (auto ti = st.torrent_file.lock()) {
            const lt::file_storage& fs = ti->files();
            files = fs.num_files();
            if (files > 0) {
                std::string first = fs.file_path(lt::file_index_t(0));
                if (files > 1) {
                    size_t slash = first.find('/');
                    first = slash == std::string::npos ? std::string() : first.substr(0, slash);
                }
                if (!first.empty())
                    path = st.save_path + (st.save_path.empty() || st.save_path.back() != '/' ? "/" : "") + first;
            }
        }
    }
    return Json::object()
        .set("id", id)
        .set("name", st.name.empty() ? id : st.name)
        .set("state", stateOf(st))
        .set("progress", std::floor(st.progress_ppm / 100.0) / 10000.0)
        .set("size", (long long)size)
        .set("done", (long long)done)
        .set("down_rate", isPaused(st) ? 0 : st.download_payload_rate) /* not updated once paused */
        .set("up_rate", isPaused(st) ? 0 : st.upload_payload_rate)
        .set("peers", st.num_peers)
        .set("seeds", st.num_seeds)
        .set("eta", eta)
        .set("save_path", st.save_path)
        .set("files", files)
        .set("path", path)
        .set("error", error)
        .set("ratio", std::round(ratio * 1000) / 1000)
        .set("uploaded", (long long)st.all_time_upload)
        .set("downloaded", (long long)st.all_time_download)
        .set("added", (long long)st.added_time)
        .set("completed", (long long)st.completed_time)
        .set("has_metadata", st.has_metadata)
        .set("queue_position", static_cast<int>(st.queue_position));
}

Json Daemon::torrentList() const
{
    Json list = Json::array();
    for (auto& st : statuses()) {
        if (const std::string* id = idOf(st.handle))
            list.push(rowFor(st, *id));
    }
    return list;
}

void Daemon::writeSnapshot(bool running)
{
    Json list = torrentList();
    std::string body = list.dump();
    if (running && body == m_lastSnapshot)
        return;
    m_lastSnapshot = body;
    Json snap = Json::object().set("running", running).set("written", (long long)time(nullptr)).set("torrents", list);
    writeText(gDir + "/torrents.json", snap.dump() + "\n");
}

/* Work: a torrent that is downloading, checking, queued or seeding. Paused
 * by hand, finished and stopped seeding, or failed: nothing to do. */
bool Daemon::hasWork(const std::vector<lt::torrent_status>& all)
{
    for (auto& st : all) {
        if (!st.errc && !isStopped(st))
            return true;
    }
    return false;
}

void Daemon::handleAlerts()
{
    std::vector<lt::alert*> alerts;
    m_session->pop_alerts(&alerts);
    for (lt::alert* a : alerts) {
        try {
            handleAlert(a);
        } catch (const std::exception& e) {
            /* A torrent removed since the alert: its handle throws. */
            say("[%s] not handled: %s", a->what(), e.what());
        }
    }
}

void Daemon::handleAlert(lt::alert* a)
{
    {
        if (gDebug && !lt::alert_cast<lt::session_stats_alert>(a))
            say("[%s] %s", a->what(), a->message().c_str());
        if (auto* ra = lt::alert_cast<lt::save_resume_data_alert>(a)) {
            m_pendingSaves--;
            const std::string* id = idOf(ra->handle);
            if (!id)
                return; /* removed since */
            std::vector<char> buf = lt::write_resume_data_buf(ra->params);
            if (!writeFile(resumePath(*id), buf.data(), buf.size()))
                say("%s: can't write its resume data: %s", id->c_str(), strerror(errno));
        } else if (auto* fa = lt::alert_cast<lt::save_resume_data_failed_alert>(a)) {
            m_pendingSaves--;
            if (fa->error != lt::errors::resume_data_not_modified)
                say("%s: resume data not saved: %s", fa->torrent_name(), fa->error.message().c_str());
        } else if (auto* ma = lt::alert_cast<lt::metadata_received_alert>(a)) {
            if (!idOf(ma->handle))
                return; /* removed since */
            if (auto ti = ma->handle.torrent_file())
                say("%s: metadata: %.1f MB, %d files, %d pieces of %d KiB", ti->name().c_str(),
                    double(ti->total_size()) / 1e6, ti->num_files(), ti->num_pieces(), ti->piece_length() / 1024);
            saveResume(ma->handle);
            m_checkSpace = true;
        } else if (auto* tf = lt::alert_cast<lt::torrent_finished_alert>(a)) {
            const std::string* id = idOf(tf->handle);
            if (!id)
                return; /* removed since */
            Entry& e = m_torrents[*id];
            auto st = tf->handle.status();
            if (st.total_payload_download > 0 && !e.notified) {
                say("%s: finished (%.1f MB this time, memory %.0f MB)", tf->torrent_name(),
                    double(st.total_payload_download) / 1e6, memoryMB());
                e.notified = true; /* not again after a recheck */
                if (m_settings.notify && !m_gameWatch.browserInFront())
                    notifyTV(st.name + " has finished downloading (" + sizeText(st.total_wanted) + ")");
            }
            saveResume(tf->handle);
        } else if (auto* pa = lt::alert_cast<lt::torrent_paused_alert>(a)) {
            if (m_stopWhy.empty())
                saveResume(pa->handle);
        } else if (auto* ru = lt::alert_cast<lt::torrent_resumed_alert>(a)) {
            saveResume(ru->handle);
        } else if (auto* da = lt::alert_cast<lt::torrent_deleted_alert>(a)) {
            say("%s: files deleted", da->torrent_name());
        } else if (auto* dfa = lt::alert_cast<lt::torrent_delete_failed_alert>(a)) {
            if (dfa->error) /* a magnet link with no metadata yet: none to delete */
                say("%s: files not deleted: %s", dfa->torrent_name(), dfa->error.message().c_str());
        } else if (auto* tc = lt::alert_cast<lt::torrent_checked_alert>(a)) {
            const std::string* id = idOf(tc->handle);
            if (!id)
                return;
            Entry& e = m_torrents[*id];
            if (e.pauseAfterCheck) { /* checked while paused: paused again */
                e.pauseAfterCheck = false;
                tc->handle.unset_flags(lt::torrent_flags::auto_managed);
                tc->handle.pause();
                say("%s: checked: paused again", id->c_str());
            }
            saveResume(tc->handle);
        } else if (auto* ls = lt::alert_cast<lt::listen_succeeded_alert>(a)) {
            if (ls->socket_type == lt::socket_type_t::tcp) {
                m_listenPort = ls->port;
                if (ls->port != m_settings.peerPort)
                    say("peer port %d was busy: listening on %d instead", m_settings.peerPort, ls->port);
                else
                    say("peers on %s:%d", ls->address.to_string().c_str(), ls->port);
            }
        } else if (auto* ss = lt::alert_cast<lt::session_stats_alert>(a)) {
            if (m_dhtNodesIdx >= 0)
                m_dhtNodes = ss->counters()[m_dhtNodesIdx];
        } else if (auto* te = lt::alert_cast<lt::tracker_error_alert>(a)) {
            /* Not the loopback socket's "skipping tracker announce
             * (unreachable)", and a tracker that's down only twice in a row
             * (its details say the rest). */
            if (!te->local_endpoint.address().is_loopback() && te->times_in_row <= 2)
                say("%s", a->message().c_str());
        } else if (auto* sf = lt::alert_cast<lt::scrape_failed_alert>(a)) {
            if (!sf->local_endpoint.address().is_loopback() && gDebug)
                say("%s", a->message().c_str());
        } else if (auto* at = lt::alert_cast<lt::add_torrent_alert>(a)) {
            if (at->error)
                say("%s", a->message().c_str());
        } else if (lt::alert_cast<lt::portmap_alert>(a) || lt::alert_cast<lt::portmap_error_alert>(a)
                   || lt::alert_cast<lt::listen_failed_alert>(a) || lt::alert_cast<lt::torrent_error_alert>(a)
                   || lt::alert_cast<lt::file_error_alert>(a) || lt::alert_cast<lt::performance_alert>(a)
                   || (a->category() & lt::alert_category::error)) {
            say("%s", a->message().c_str());
        }
    }
}

/* Once a second: seeding limits, ending when there's nothing to do, the
 * snapshot, the log line, resume data. */
void Daemon::tick()
{
    m_ticks++;
    watchGame();
    auto all = statuses();
    if (m_checkSpace || m_ticks % 10 == 0) {
        m_checkSpace = false;
        checkSpace(all);
    }
    for (auto& st : all) {
        if (!st.is_finished || isStopped(st) || st.errc)
            continue;
        const std::string* id = idOf(st.handle);
        auto it = id ? m_torrents.find(*id) : m_torrents.end();
        if (it == m_torrents.end())
            continue;
        const Entry& e = it->second;
        double ratio = st.total_wanted_done > 0 ? double(st.all_time_upload - e.uploadBase) / double(st.total_wanted_done) : 0;
        std::int64_t seeded = std::int64_t(st.seeding_duration.count()) - e.seedSecondsBase;
        char why[96] = "";
        if (!m_settings.seed)
            snprintf(why, sizeof why, "seeding is off");
        else if (m_settings.seedRatio > 0 && ratio >= m_settings.seedRatio)
            snprintf(why, sizeof why, "ratio %.2f reached", ratio);
        else if (m_settings.seedMinutes > 0 && seeded >= std::int64_t(m_settings.seedMinutes) * 60)
            snprintf(why, sizeof why, "seeded for %d minutes", m_settings.seedMinutes);
        if (why[0]) {
            say("%s: stops seeding (%s)", st.name.c_str(), why);
            st.handle.unset_flags(lt::torrent_flags::auto_managed);
            st.handle.pause(lt::torrent_handle::graceful_pause);
        }
    }

    auto now = std::chrono::steady_clock::now();
    if (hasWork(all)) {
        m_idle = false;
    } else if (!m_idle) {
        m_idle = true;
        m_idleSince = now;
        say("nothing to do: ending in %d s unless a torrent is added or resumed", gIdleSeconds);
    } else if (now - m_idleSince >= std::chrono::seconds(gIdleSeconds)) {
        stop("nothing left to do");
    }

    if (m_ticks % 5 == 0)
        m_session->post_session_stats();
    if (m_ticks % 15 == 0)
        writeSnapshot(true);
    /* Every minute: rest mode or a crash can end us without a word, and
     * what came in since the last save is downloaded again. */
    if (m_ticks % 60 == 0) {
        for (auto& st : all) {
            if (st.need_save_resume)
                saveResume(st.handle, lt::torrent_handle::only_if_modified);
        }
    }
    if (m_ticks % 300 == 0) {
        long long down = 0, up = 0;
        int active = 0;
        for (auto& st : all) {
            down += st.download_payload_rate;
            up += st.upload_payload_rate;
            if (!isPaused(st))
                active++;
        }
        int threads;
        double mb = memoryMB(&threads);
        say("%zu torrent(s), %d active, down %.2f MB/s, up %.2f MB/s, DHT nodes %lld, memory %.0f MB (heap %.1f), %d threads, %d fds",
            all.size(), active, double(down) / 1e6, double(up) / 1e6, m_dhtNodes, mb, heapMB(), threads, openFds());
    }
}

/* ---- the API ------------------------------------------------------------- */

/* The link server's rule (TORRENT-PLAN.md, the LAN page): a name a web
 * page's DNS can't point at us. */
bool goodHost(const std::string& hostHeader)
{
    std::string host = hostHeader;
    if (!host.empty() && host[0] == '[')
        return host.find(']') != std::string::npos; /* an IPv6 literal */
    size_t colon = host.find(':');
    if (colon != std::string::npos)
        host = host.substr(0, colon);
    if (host.empty())
        return false;
    for (auto& c : host)
        c = char(tolower((unsigned char)c));
    if (host == "localhost")
        return true;
    if (host.find_first_not_of("0123456789.") == std::string::npos)
        return true; /* an IPv4 literal */
    if (host.find('.') == std::string::npos)
        return true;
    for (const char* suffix : { ".local", ".lan", ".home" }) {
        size_t n = strlen(suffix);
        if (host.size() > n && host.compare(host.size() - n, n, suffix) == 0)
            return true;
    }
    return false;
}

std::string Daemon::lanAuthorize(const pt::Request& req, bool& authorized)
{
    m_lan.refresh();
    auto now = std::chrono::steady_clock::now();
    std::string pin = req.header("x-ps5-pin");
    if (pin.empty())
        pin = req.param("pin");
    if (m_lan.off)
        return "push-off: the PS5 lets no other device in (Settings, Link server on the network)";
    if (m_lan.pin.empty())
        return "no PIN: set one in the browser's Settings (Phone and computer) to use this page";
    if (now < m_lan.allUntil)
        return "too many wrong PINs on this network: wait five minutes";
    Lan::Tries& t = m_lan.tries[req.peer];
    if (now < t.until)
        return "too many wrong PINs: wait a minute";
    if (pin.empty())
        return "PIN needed";
    if (sameSecret(pin, m_lan.pin)) {
        t.wrong = 0;
        authorized = true;
        return "";
    }
    if (++t.wrong >= 5) {
        t.wrong = 0;
        t.until = now + std::chrono::seconds(60);
        say("LAN: five wrong PINs from %s: refused for a minute", req.peer.c_str());
    }
    if (now - m_lan.wrongSince > std::chrono::seconds(60)) {
        m_lan.wrongSince = now;
        m_lan.wrongNow = 0;
    }
    if (++m_lan.wrongNow >= 10) {
        m_lan.wrongNow = 0;
        m_lan.allUntil = now + std::chrono::minutes(5);
        say("LAN: ten wrong PINs in a minute: every PIN refused for five minutes");
    }
    if (m_lan.tries.size() > 256) { /* the ones with nothing to remember */
        for (auto i = m_lan.tries.begin(); i != m_lan.tries.end();)
            i = i->second.wrong == 0 && now >= i->second.until ? m_lan.tries.erase(i) : std::next(i);
        if (m_lan.tries.size() > 4096)
            m_lan.tries.clear(); /* the limit for the whole LAN still holds */
    }
    return "wrong PIN";
}

/* A LAN request with its header in: its body is only read with the PIN
 * (or the token). The page and /api/status need neither. */
bool Daemon::gate(const pt::Request& req, pt::Response& out)
{
    const std::string& p = req.path;
    const std::string& length = req.header("content-length");
    if ((length.empty() || length == "0") && (p == "/" || p == "/index.html" || p == "/api/status" || req.method == "OPTIONS"))
        return true; /* the handler answers (or refuses) these */
    if (sameSecret(req.header("x-ps5wk-token"), m_token))
        return true;
    bool authorized = false;
    std::string why = lanAuthorize(req, authorized);
    if (authorized)
        return true;
    out = reply(403, fail(why).set("pin", !m_lan.off && !m_lan.pin.empty()));
    return false;
}

pt::Response Daemon::handle(const pt::Request& req)
{
    bool lan = !req.loopback;
    if (lan)
        m_lan.refresh();
    const std::string& host = req.header("host");
    if (!host.empty() && !goodHost(host))
        return reply(403, fail("refused: Host \"" + host + "\""));
    const std::string& origin = req.header("origin");
    if (!origin.empty() && origin != "http://" + host)
        return reply(403, fail("refused: a request from another site"));
    if (req.method == "OPTIONS")
        return reply(405, fail("no cross-origin requests")); /* and no CORS headers */
    bool authorized = sameSecret(req.header("x-ps5wk-token"), m_token);
    const std::string& p = req.path;
    bool get = req.method == "GET", post = req.method == "POST";

    /* The LAN page; on the console itself, Downloads in the browser. */
    if (p == "/" || p == "/index.html") {
        if (!get)
            return reply(405, fail("GET only"));
        pt::Response r { 200, kLanPage, "text/html; charset=utf-8" };
        return r;
    }
    /* From the LAN: the link server's PIN instead of the token. */
    std::string lanRefused;
    if (lan && !authorized)
        lanRefused = lanAuthorize(req, authorized);
    if (p == "/api/status") {
        if (!get)
            return reply(405, fail("GET only"));
        return apiStatus(authorized);
    }
    if (p.compare(0, 5, "/api/") != 0)
        return reply(404, fail("no such page"));
    if (!authorized)
        return reply(403, fail(lan ? lanRefused : "wrong or missing X-PS5WK-Token").set("pin", lan && !m_lan.off && !m_lan.pin.empty()));

    Json body = Json::object();
    if (post && !req.body.empty()) {
        std::string why;
        if (!Json::parse(req.body, body, why))
            return reply(400, fail("the body isn't JSON: " + why));
        if (!body.isObject())
            return reply(400, fail("the body must be a JSON object"));
    }
    if (p == "/api/torrents") {
        if (!get)
            return reply(405, fail("GET only"));
        return reply(200, Json::object().set("torrents", torrentList()));
    }
    if (p == "/api/settings") {
        if (get)
            return reply(200, m_settings.toJson());
        if (post && lan) {
            for (auto& kv : body.members()) {
                static const char* const lanKeys[] = { "download_limit", "upload_limit", "seed", "seed_ratio", "seed_minutes", "games", "notify" };
                if (std::find_if(std::begin(lanKeys), std::end(lanKeys), [&](const char* k) { return kv.first == k; }) == std::end(lanKeys))
                    return reply(403, fail("\"" + kv.first + "\" can only be changed on the PS5"));
            }
        }
        if (post)
            return apiSettings(body);
        return reply(405, fail("GET or POST"));
    }
    if (p == "/api/add") {
        if (!post)
            return reply(405, fail("POST only"));
        if (!m_stopWhy.empty())
            return reply(503, fail("the daemon is ending"));
        if (lan) {
            if (!body["path"].isNull())
                return reply(403, fail("from another device: a magnet link or a .torrent's contents, not a path"));
            const Json& save = body["save_path"];
            if (!save.isNull() && !(save.isString() && lanSavePath(save.string(), m_settings.savePath)))
                return reply(403, fail("from another device: save_path must be the download folder (" + m_settings.savePath + ") or a folder in it"));
        }
        return apiAdd(body);
    }
    if (p == "/api/quit") {
        if (!post)
            return reply(405, fail("POST only"));
        if (lan)
            return reply(403, fail("only from the PS5"));
        stop("asked to (/api/quit)");
        return reply(200, Json::object().set("ok", true));
    }
    const std::string prefix = "/api/torrent/";
    if (p.compare(0, prefix.size(), prefix) == 0) {
        std::string rest = p.substr(prefix.size());
        size_t slash = rest.find('/');
        std::string id = rest.substr(0, slash);
        if (!isId(id))
            return reply(404, fail("not a torrent id"));
        if (slash == std::string::npos) {
            if (!get)
                return reply(405, fail("GET only"));
            return apiTorrent(id);
        }
        if (!post)
            return reply(405, fail("POST only"));
        return apiAction(id, rest.substr(slash + 1), body);
    }
    return reply(404, fail("no such API"));
}

pt::Response Daemon::apiStatus(bool full)
{
    Json j = Json::object().set("app", "parallax-torrent").set("version", kVersion);
    m_lan.refresh();
    j.set("lan", Json::object().set("listening", m_lan.listening).set("off", m_lan.off).set("pin", !m_lan.pin.empty()));
    if (!full)
        return reply(200, j);
    auto all = statuses();
    long long down = 0, up = 0;
    for (auto& st : all) {
        down += st.download_payload_rate;
        up += st.upload_payload_rate;
    }
    int threads = -1;
    Json endsIn;
    if (m_idle) {
        double left = gIdleSeconds - std::chrono::duration<double>(std::chrono::steady_clock::now() - m_idleSince).count();
        endsIn = Json(std::max(0.0, std::ceil(left)));
    }
    j.set("libtorrent", LIBTORRENT_VERSION)
        .set("pid", int(getpid()))
        .set("uptime", (long long)(time(nullptr) - m_started))
        .set("api_port", m_http.port())
        .set("peer_port", m_listenPort)
        .set("dht_nodes", m_dhtNodes)
        .set("down_rate", down)
        .set("up_rate", up)
        .set("torrents", (long long)all.size())
        .set("has_work", hasWork(all))
        .set("ends_in", endsIn)
        .set("ending", !m_stopWhy.empty())
        .set("game", m_game.empty() ? Json() : Json(m_game))
        .set("games", m_settings.games)
        .set("only_copy", true) /* we hold torrent.lock */
        .set("memory_mb", std::round(memoryMB(&threads)))
        .set("heap_mb", std::round(heapMB() * 10) / 10)
        .set("threads", threads)
        .set("fds", openFds());
    return reply(200, j);
}

pt::Response Daemon::apiAdd(const Json& body)
{
    lt::add_torrent_params p;
    lt::error_code ec;
    int sources = int(body.has("magnet")) + int(body.has("torrent")) + int(body.has("path"));
    if (sources != 1)
        return reply(400, fail("give one of magnet, torrent (base64) or path"));
    if (body.has("magnet")) {
        const Json& m = body["magnet"];
        if (!m.isString() || m.string().compare(0, 8, "magnet:?") != 0)
            return reply(400, fail("magnet must be a magnet: link"));
        p = lt::parse_magnet_uri(m.string(), ec);
        if (ec)
            return reply(400, fail("not a magnet link libtorrent can use: " + ec.message()));
    } else {
        std::shared_ptr<lt::torrent_info> ti;
        if (body.has("torrent")) {
            std::vector<char> data;
            if (!body["torrent"].isString() || !decodeBase64(body["torrent"].string(), data))
                return reply(400, fail("torrent must be the .torrent file in base64"));
            ti = std::make_shared<lt::torrent_info>(lt::span<const char>(data.data(), long(data.size())), ec, lt::from_span);
        } else {
            const Json& path = body["path"];
            if (!path.isString() || path.string().empty() || path.string()[0] != '/')
                return reply(400, fail("path must be the absolute path of a .torrent file"));
            struct stat st;
            if (stat(path.string().c_str(), &st) != 0)
                return reply(400, fail(path.string() + ": " + strerror(errno)));
            ti = std::make_shared<lt::torrent_info>(path.string(), ec);
        }
        if (ec)
            return reply(400, fail("not a .torrent file libtorrent can use: " + ec.message()));
        p.ti = ti;
    }

    if (body["paused"].isBool() && body["paused"].boolean()) {
        p.flags &= ~lt::torrent_flags::auto_managed;
        p.flags |= lt::torrent_flags::paused;
    } else {
        p.flags |= lt::torrent_flags::auto_managed;
    }
    for (const char* key : { "trackers", "peers" }) {
        const Json& list = body[key];
        if (list.isNull())
            continue;
        if (!list.isArray())
            return reply(400, fail(std::string(key) + " must be a list"));
        for (auto& v : list.items()) {
            if (!v.isString())
                return reply(400, fail(std::string(key) + " must be a list of strings"));
            if (key[0] == 't') {
                p.trackers.push_back(v.string());
                continue;
            }
            /* "ip:port" or "[ipv6]:port": a peer to try first (the tests'
             * seeder; magnet links carry them as x.pe). */
            const std::string& s = v.string();
            size_t colon = s.rfind(':');
            std::string ip = colon == std::string::npos ? "" : s.substr(0, colon);
            if (ip.size() > 2 && ip.front() == '[' && ip.back() == ']')
                ip = ip.substr(1, ip.size() - 2);
            int port = colon == std::string::npos ? 0 : atoi(s.c_str() + colon + 1);
            lt::error_code aec;
            lt::address addr = lt::make_address(ip, aec);
            if (aec || port <= 0 || port > 65535)
                return reply(400, fail("peers: \"" + s + "\" isn't ip:port"));
            p.peers.emplace_back(addr, std::uint16_t(port));
        }
    }

    /* Added before (by either hash: a v2 magnet link's torrent may be
     * hybrid): it gets the trackers and peers given now. */
    std::string id = idFor(p.ti ? p.ti->info_hashes() : p.info_hashes);
    auto existing = m_torrents.find(id);
    if (existing == m_torrents.end()) {
        const lt::info_hash_t ih = p.ti ? p.ti->info_hashes() : p.info_hashes;
        for (auto i = m_torrents.begin(); i != m_torrents.end() && existing == m_torrents.end(); ++i) {
            if (hasId(ih, i->first))
                existing = i;
            else if (i->second.handle.is_valid()) {
                lt::info_hash_t theirs = i->second.handle.info_hashes();
                if ((ih.has_v1() && theirs.has_v1() && ih.v1 == theirs.v1) || (ih.has_v2() && theirs.has_v2() && ih.v2 == theirs.v2))
                    existing = i;
            }
        }
        if (existing != m_torrents.end())
            id = existing->first;
    }
    if (existing != m_torrents.end()) {
        const lt::torrent_handle& h = existing->second.handle;
        for (auto& t : p.trackers)
            h.add_tracker(lt::announce_entry(t));
        for (auto& ep : p.peers)
            h.connect_peer(ep);
        lt::torrent_status st = h.status(lt::torrent_handle::query_name);
        return reply(200, Json::object().set("id", id).set("existing", true).set("name", st.name.empty() ? id : st.name));
    }

    const Json& save = body["save_path"];
    if (!save.isNull() && (!save.isString() || !goodSavePath(save.string())))
        return reply(400, fail("save_path must be an absolute folder"));
    p.save_path = save.isString() ? save.string() : m_settings.savePath;
    if (!makeDirs(p.save_path))
        return reply(400, fail("can't make the folder " + p.save_path + ": " + strerror(errno)));

    /* The resume file first, from what we were given: a magnet link has no
     * resume data from libtorrent until its metadata comes. */
    std::vector<char> buf = lt::write_resume_data_buf(p);
    if (!writeFile(resumePath(id), buf.data(), buf.size()))
        return reply(500, fail(std::string("can't write the resume file: ") + strerror(errno)));
    std::string name = p.ti ? p.ti->name() : p.name;
    std::string savePath = p.save_path;
    lt::torrent_handle h = m_session->add_torrent(std::move(p), ec);
    if (ec) {
        unlink(resumePath(id).c_str());
        return reply(500, fail("libtorrent: " + ec.message()));
    }
    m_torrents[id].handle = h;
    m_ids[h] = id;
    say("added %s \"%s\" into %s", id.c_str(), name.c_str(), savePath.c_str());
    m_idle = false;
    m_checkSpace = true;
    writeSnapshot(true);
    return reply(200, Json::object().set("id", id).set("existing", false).set("name", name.empty() ? id : name));
}

pt::Response Daemon::apiTorrent(const std::string& id)
{
    auto it = m_torrents.find(id);
    if (it == m_torrents.end())
        return reply(404, fail("no torrent " + id));
    const lt::torrent_handle& h = it->second.handle;
    lt::torrent_status st = h.status(lt::torrent_handle::query_name | lt::torrent_handle::query_save_path
        | lt::torrent_handle::query_torrent_file);
    Json j = rowFor(st, id);
    Json files = Json::array();
    if (auto ti = st.torrent_file.lock()) {
        std::vector<std::int64_t> progress;
        h.file_progress(progress, lt::torrent_handle::piece_granularity);
        const lt::file_storage& fs = ti->files();
        for (lt::file_index_t i(0); i < fs.end_file(); i++) {
            if (fs.pad_file_at(i))
                continue;
            std::size_t n = std::size_t(static_cast<int>(i));
            files.push(Json::object()
                    .set("path", fs.file_path(i))
                    .set("size", (long long)fs.file_size(i))
                    .set("done", n < progress.size() ? (long long)progress[n] : 0LL));
        }
        j.set("pieces", ti->num_pieces()).set("piece_size", ti->piece_length()).set("comment", ti->comment())
            .set("creator", ti->creator());
    }
    Json trackers = Json::array();
    for (const lt::announce_entry& ae : h.trackers()) {
        std::string message;
        bool working = false, updating = false;
        int seeds = -1, leechers = -1;
        for (const lt::announce_endpoint& ep : ae.endpoints) {
            /* Announces go out from each listen socket; the loopback one
             * never announces ("skipping tracker announce (unreachable)"). */
            if (ep.local_endpoint.address().is_loopback())
                continue;
            for (const lt::announce_infohash& aih : ep.info_hashes) {
                if (aih.fails == 0 && aih.start_sent)
                    working = true;
                if (aih.updating)
                    updating = true;
                if (!aih.message.empty())
                    message = aih.message;
                else if (aih.last_error && message.empty())
                    message = aih.last_error.message();
                seeds = std::max(seeds, aih.scrape_complete);
                leechers = std::max(leechers, aih.scrape_incomplete);
            }
        }
        trackers.push(Json::object()
                .set("url", ae.url)
                .set("tier", int(ae.tier))
                .set("working", working)
                .set("updating", updating)
                .set("message", message)
                .set("seeds", seeds)
                .set("leechers", leechers));
    }
    const lt::info_hash_t& ih = st.info_hashes;
    j.set("files", files)
        .set("trackers", trackers)
        .set("info_hash_v1", ih.has_v1() ? Json(hexOf(ih.v1)) : Json())
        .set("info_hash_v2", ih.has_v2() ? Json(hexOf(ih.v2)) : Json())
        .set("magnet", lt::make_magnet_uri(h))
        .set("seeding_seconds", (long long)st.seeding_duration.count())
        .set("active_seconds", (long long)st.active_duration.count())
        .set("connections", st.num_connections);
    return reply(200, j);
}

pt::Response Daemon::apiAction(const std::string& id, const std::string& action, const Json& body)
{
    auto it = m_torrents.find(id);
    if (it == m_torrents.end())
        return reply(404, fail("no torrent " + id));
    lt::torrent_handle h = it->second.handle;
    if (action == "pause") {
        h.unset_flags(lt::torrent_flags::auto_managed);
        h.pause(lt::torrent_handle::graceful_pause);
        say("%s: paused", id.c_str());
    } else if (action == "resume") {
        lt::torrent_status st = h.status(lt::status_flags_t {});
        if (st.is_finished) {
            /* Seeding again by hand: the limits count from now. */
            it->second.uploadBase = st.all_time_upload;
            it->second.seedSecondsBase = st.seeding_duration.count();
        }
        if (st.errc)
            h.clear_error();
        it->second.note.clear();
        h.set_flags(lt::torrent_flags::auto_managed);
        h.resume();
        m_idle = false;
        m_checkSpace = true; /* paused again at once if there still isn't room */
        say("%s: resumed", id.c_str());
    } else if (action == "recheck") {
        /* A paused torrent only checks once it runs: it runs for the check
         * and is paused again after it (torrent_checked_alert). */
        lt::torrent_status st = h.status(lt::status_flags_t {});
        if (isStopped(st)) {
            it->second.pauseAfterCheck = true;
            h.resume();
        }
        h.force_recheck();
        m_idle = false;
        say("%s: checking its files again", id.c_str());
    } else if (action == "remove") {
        const Json& del = body["delete_files"];
        if (!del.isNull() && !del.isBool())
            return reply(400, fail("delete_files must be true or false"));
        bool deleteFiles = del.isBool() && del.boolean();
        m_ids.erase(h); /* first: an expired handle's hash changes */
        m_session->remove_torrent(h, deleteFiles ? lt::session_handle::delete_files : lt::remove_flags_t {});
        m_torrents.erase(it);
        unlink(resumePath(id).c_str());
        say("%s: removed%s", id.c_str(), deleteFiles ? ", its files too" : "");
        writeSnapshot(true);
    } else {
        return reply(404, fail("no action \"" + action + "\" (pause, resume, recheck, remove)"));
    }
    return reply(200, Json::object().set("ok", true));
}

pt::Response Daemon::apiSettings(const Json& body)
{
    std::string why;
    Settings before = m_settings;
    if (!m_settings.apply(body, why))
        return reply(400, fail(why));
    if (!saveSettings()) {
        m_settings = before;
        return reply(500, fail("can't write settings.json"));
    }
    applySettings();
    say("settings changed: %s", body.dump().c_str());
    return reply(200, m_settings.toJson());
}

/* ---- start and end --------------------------------------------------------- */

void Daemon::shutdown()
{
    m_gameWatch.quit();
    say("ending (%s): saving resume data", m_stopWhy.c_str());
    m_http.close();
    unlink((gDir + "/port").c_str());
    m_session->pause();
    for (auto& kv : m_torrents)
        saveResume(kv.second.handle, lt::torrent_handle::flush_disk_cache);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (m_pendingSaves > 0 && std::chrono::steady_clock::now() < deadline) {
        m_session->wait_for_alert(std::chrono::milliseconds(250));
        handleAlerts();
    }
    if (m_pendingSaves > 0)
        say("%d resume save(s) didn't finish in time", m_pendingSaves);
    writeSnapshot(false);
    m_session.reset(); /* waits for the trackers to hear we stopped (a second or two) */
    say("bye");
}

int Daemon::run()
{
    m_started = time(nullptr);
    if (!loadSettings() || !loadToken())
        return 1;

    std::string why;
    m_lan.refresh();
    m_lan.listening = !m_lan.off;
    int port = m_http.listen(m_lan.listening ? "0.0.0.0" : "127.0.0.1", kApiFirst, kApiLast, why);
    if (!why.empty())
        say("API: %s", why.c_str());
    if (port < 0) {
        say("API: no free port in %d-%d: exiting", kApiFirst, kApiLast);
        return 1;
    }

    lt::session_params sp(m_settings.pack());
    sp.disk_io_constructor = lt::posix_disk_io_constructor;
    m_session = std::make_unique<lt::session>(std::move(sp));
    /* The speed limits hold for peers on the LAN too (libtorrent leaves
     * them out by default; qBittorrent's default is to include them). */
    lt::ip_filter classes;
    std::uint32_t global = 1u << static_cast<std::uint32_t>(lt::session::global_peer_class_id);
    classes.add_rule(lt::make_address("0.0.0.0"), lt::make_address("255.255.255.255"), global);
    classes.add_rule(lt::make_address("::"), lt::make_address("ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff"), global);
    m_session->set_peer_class_filter(classes);
    m_dhtNodesIdx = lt::find_metric_idx("dht.dht_nodes");
    loadResumeFiles();
    m_gameWatch.start();

    /* Last: the browser takes the port file as "it's up". */
    if (!writeText(gDir + "/port", std::to_string(port) + "\n")) {
        say("can't write the port file: %s", strerror(errno));
        return 1;
    }
    if (m_lan.listening)
        say("API on port %d, the LAN page at http://<this PS5>:%d/ (%s)", port, port,
            m_lan.pin.empty() ? "no PIN in push-pin.txt: the page asks for one" : "with the link server's PIN");
    else
        say("API on 127.0.0.1:%d (push-off: no LAN page)", port);

    tick(); /* knows at once whether there's anything to do */
    auto lastTick = std::chrono::steady_clock::now();
    auto handler = [this](const pt::Request& r) { return handle(r); };
    auto gateFn = [this](const pt::Request& r, pt::Response& out) { return gate(r, out); };
    while (m_stopWhy.empty()) {
        try {
            m_http.poll(200, handler, gateFn);
            handleAlerts();
            if (gSignal)
                stop("signal " + std::to_string(int(gSignal)));
            auto now = std::chrono::steady_clock::now();
            if (now - lastTick >= std::chrono::seconds(1)) {
                lastTick = now;
                tick();
            }
        } catch (const std::exception& e) {
            /* Ends properly: the resume data is saved. */
            stop(std::string("an exception: ") + e.what());
        }
    }
    shutdown();
    return 0;
}

/* The C++ runtime: a throw of ours, and one from inside libtorrent. A
 * payload whose __cxa_throw comes from the system's libc can't unwind
 * through its own code and crashes here (PS5 Backup Center's finding). */
bool exceptionsWork()
{
    try {
        throw std::runtime_error("ours");
    } catch (const std::exception&) {
    }
    try {
        lt::parse_magnet_uri("not a magnet link");
        return false;
    } catch (const lt::system_error&) {
    }
    return true;
}

} // namespace

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--dir" && i + 1 < argc)
            gDir = argv[++i];
        else if (a == "--idle" && i + 1 < argc)
            gIdleSeconds = std::max(1, atoi(argv[++i]));
        else if (a == "--debug")
            gDebug = true;
        else if (a == "--data" && i + 1 < argc)
            gDataDir = argv[++i];
#ifdef __APPLE__
        else if (a == "--free-mb" && i + 1 < argc)
            gFakeFreeMB = std::max(0LL, atoll(argv[++i]));
#endif
    }
    if (gDataDir.empty()) {
        size_t slash = gDir.find_last_of('/');
        gDataDir = slash == std::string::npos || slash == 0 ? std::string("/") : gDir.substr(0, slash);
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, onSignal);
    signal(SIGINT, onSignal);
    umask(0);
    readLaunchHeader();
    if (!makeDirs(gDir) || !makeDir(gDir + "/resume")) {
        fprintf(stderr, "parallax-torrent: can't make %s\n", gDir.c_str());
        return 1;
    }
    openLog();
    gDebug = gDebug || access((gDir + "/debug").c_str(), F_OK) == 0;

    int lock = open((gDir + "/torrent.lock").c_str(), O_RDWR | O_CREAT, 0666);
    /* The browser starts a copy when the last one is ending (its port file
     * gone, its resume data still being saved, up to 20 s): that one waits
     * for the lock. A copy that keeps running answers its API, and the
     * browser doesn't start another then. */
    bool locked = lock >= 0 && flock(lock, LOCK_EX | LOCK_NB) == 0;
    if (!locked && lock >= 0 && access((gDir + "/port").c_str(), F_OK) != 0) {
        say("waiting for the copy that is ending (torrent.lock)");
        for (int i = 0; i < 60 && !locked && !gSignal; i++) {
            usleep(500 * 1000);
            locked = flock(lock, LOCK_EX | LOCK_NB) == 0;
        }
    }
    if (!locked) {
        say("another copy is running (torrent.lock): exiting");
        return 1;
    }
    fcntl(lock, F_SETFD, FD_CLOEXEC);
    say("parallax-torrent %s, libtorrent %s, pid %d", kVersion, LIBTORRENT_VERSION, int(getpid()));
    if (!exceptionsWork()) {
        say("C++ exceptions don't work in this build: exiting");
        return 1;
    }
    try {
        Daemon d;
        return d.run();
    } catch (const std::exception& e) {
        say("ended by an exception: %s", e.what());
        unlink((gDir + "/port").c_str());
        return 1;
    }
}
