/*
 * Jelly5 — Jellyfin for PS5
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The app: accounts ("Hvem ser på?", sign-in with a password or Quick Connect),
 * the tabbed UI (Hjem, Filmer, Serier, Søk, Innstillinger) drawn on the GPU,
 * detail pages, and playback on the native player with the PS5 device profile.
 *
 * Hardware bring-up follows Nuvio PS5 (and EVO Player before it): decoder
 * probes and module loads run before anything else touches the process.
 */
#include "jelly5_playback.h"
#include "jf/jf_http.h"
#include "jf/jf_discovery.h"
#include "app/accounts.h"
#include "app/livetv.h"
#include "app/i18n.h"
#include "app/perf.h"
#include "app/remote.h"
#include "app/seerr_service.h"
#include "app/spawn.h"
#include "app/syncplay.h"
#include "app/settings.h"
#include "platform/ime.h"
#include "jf/jf_client.h"
#include "nuvio_input.h"
#include "nuvio_player.h"
#include "gfx/art.h"
#include "gfx/gfx.h"
#include "gfx/gfx_pool.h"
#include "ui/album.h"
#include "ui/detail.h"
#include "ui/home.h"
#include "ui/library.h"
#include "ui/livetv.h"
#include "ui/nav.h"
#include "ui/now_playing.h"
#include "ui/person.h"
#include "ui/login.h"
#include "ui/profiles.h"
#include "ui/screensaver.h"
#include "ui/search.h"
#include "ui/seerr_detail.h"
#include "ui/settings_screen.h"
#include "ui/syncplay_screen.h"
#include "ui_image.h"
#include "ui_assets.h"
#include "ui_text.h"

#include "evo_adec.h"
#include "evo_agc_runtime.h"
#include "evo_boot_log.h"
#include "jelly5_vr.h"
#include "evo_boot_trace.h"
#include "evo_direct_mem.h"
#include "evo_hw.h"
#include "evo_vdec.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <pthread_np.h>
#include <signal.h>
#include <ucontext.h>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

extern "C" {
#include "cJSON.h"
#include <libavformat/avformat.h>
#include <libavutil/log.h>

int sceUserServiceInitialize(void *params);
int sceUserServiceGetLoginUserIdList(int user_ids[4]);
int scePadInit(void);
int sceKernelSendNotificationRequest(int, void *, unsigned long, int);
int sceSystemServiceHideSplashScreen(void);
void evo_log_alloc_state(const char *when);
extern int g_ps5_user_id;
}

#ifndef JELLY5_SERVER
#define JELLY5_SERVER ""   /* set from JF_URL in .env.local at build time; else the login asks */
#endif
#ifndef JELLY5_VERSION
#define JELLY5_VERSION "0.0.1"
#endif

/* Development builds: the start-up timeline, in seconds since the process began
 * (the system's own clock, so the time before main counts too), with where the
 * pictures came from. Each mark once per start. */
extern "C" uint64_t sceKernelGetProcessTime(void);
#ifdef JELLY5_LOG_HOST
static void startup_mark(const char *what)
{
    static std::mutex lock;   /* marked from the sign-in, home and main threads */
    std::lock_guard<std::mutex> g(lock);
    static const char *seen[8];
    for (const char *&s : seen) {
        if (s == what)
            return;
        if (!s) {
            s = what;
            int disk = 0, net = 0;
            double net_ms = 0;
            ui_image_fetch_stats(&disk, &net, &net_ms);
            evo_bt("startup: %-14s %6.2f s   (pictures: %d from disk, %d from the network in %.0f ms)", what,
                   sceKernelGetProcessTime() / 1e6, disk, net, net_ms);
            return;
        }
    }
}
#else
static void startup_mark(const char *) {}
#endif

namespace evo {
extern int DisplayWidth;
extern int DisplayHeight;
}

namespace {

/* The player's decode surfaces (UI textures have their own pool, src/gfx). */
constexpr size_t kDirectMemPool = 128u * 1024u * 1024u;

int s_user = 0;

/* ---- app state: written by worker threads, read by the render loop ---------------- */
enum class Phase { Connecting, Gate, Loading, Home, Failed };
enum class Gate { None, Profiles, Login };

struct GateRequest {
    Gate kind = Gate::None;
    std::string server, user;
    bool can_cancel = false;
    bool known_server = false;   /* signed in to before: the login skips its address */
    bool return_to = false;      /* Profiles: the one the login came from, on the server it showed */
};

struct State {
    std::mutex lock;
    Phase phase = Phase::Connecting;
    std::string message;
    std::string server_name, server_version;
    ui::HomeModel model;
    std::vector<jf::Item> views;        /* the user's libraries, in their order */
    GateRequest gate;                   /* a gate screen the main thread should open */
    /* The account's server was found at a new address (it did not answer at the
     * saved one): the main thread signs in there, on a client for that address. */
    accounts::Account follow;
    bool follow_set = false;
    unsigned follow_session = 0;        /* the sign-in it came from: stale once the viewer moved on */
    /* Seerr's tab: its rows, and how their loading goes. */
    ui::HomeModel discover;
    bool discover_loading = false, discover_failed = false;
    bool discover_more_loading = false;   /* a next page of one of its rows */
    double discover_more_retry_at = 0;    /* after a failed page: not before (now_s) */
    struct DiscoverAppend {
        int shelf, page;
        bool more;
        std::vector<jf::Item> items;
    };
    std::vector<DiscoverAppend> discover_appends;   /* next pages for the screen's rows, not yet taken */
    /* Home's "Nylig lagt til" rows: a next page of one of them, as Seerr's above. */
    bool latest_more_loading = false;
    double latest_more_retry_at = 0;
    struct LatestAppend {
        std::string library;
        int start;
        bool more;
        std::vector<jf::Item> items;
    };
    std::vector<LatestAppend> latest_appends;
    bool discover_again = false;        /* asked for while loading (the language moved on): once more */
    double discover_at = -1;            /* when it last loaded (now_s), -1 never */
    /* A queue found off the render thread (a phone's Play, an Instant Mix): the
     * main thread plays it, unless the viewer moved on (another account, another play). */
    struct Resolved {
        std::vector<jf::Item> queue;
        size_t start = 0;
        bool remote = false, group = false;
        unsigned session = 0, plays = 0;
    };
    Resolved resolved;
    bool resolved_set = false;
};
State s_state;
unsigned s_model_version = 0, s_home_version = 0;   /* model published / taken by Home */
std::atomic<unsigned> s_discover_version{0};   /* Seerr's tab: published (bumped off the render thread) */
unsigned s_discover_taken = 0;                 /* ... and taken */
std::atomic<unsigned> s_discover_appended{0};  /* a next page queued for its rows (a frame to take it) */
std::atomic<unsigned> s_session{0};                 /* bumped on every account change */

/* One client per session, configured before anyone uses it and never changed or
 * freed after: a request still running for the last account finishes on its own
 * client (and its result is dropped), never on the new account's half-set one. */
jf::Client *s_client = nullptr;
std::vector<std::unique_ptr<jf::Client>> s_clients;
std::string s_device;

jf::Client *new_client(const std::string &server)
{
    s_clients.emplace_back(new jf::Client(server, s_device, "PlayStation 5"));
    return s_clients.back().get();
}

jf::Client *client_for(const accounts::Account &a)
{
    jf::Client *c = new_client(a.server);
    c->set_kind(jf::kind_of_key(a.kind));
    c->set_session(a.token, a.user_id, a.user_name);
    c->note_image_tag(a.image_tag);
    return c;
}

void set_phase(Phase p, const std::string &message = std::string())
{
    std::lock_guard<std::mutex> g(s_state.lock);
    s_state.phase = p;
    s_state.message = message;
}

double now_s()
{
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

void notify(const char *text)
{
    struct { char pad[45]; char msg[3075]; } n;
    std::memset(&n, 0, sizeof n);
    std::snprintf(n.msg, sizeof n.msg, "%s", text);
    sceKernelSendNotificationRequest(0, &n, sizeof n, 0);
}

void av_log_to_boot_log(void *, int level, const char *fmt, va_list vl)
{
    if (level > AV_LOG_WARNING)
        return;
    char line[512];
    int n = std::vsnprintf(line, sizeof line, fmt, vl);
    if (n <= 0)
        return;
    if (n >= (int)sizeof line)
        n = (int)sizeof line - 1;
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
        line[--n] = '\0';
    /* Every JSON request over avio ends this way (no Content-Length): not news. */
    if (n && !std::strstr(line, "Stream ends prematurely"))
        evo_bt("ffmpeg[%d]: %s", level, line);
}

/* The app's start, as the linker lays it out (for the crash report's offsets).
 * Its code is the first segment, about 24 MB: offsets under 32 MB are code. */
extern "C" char __ehdr_start[] __attribute__((weak));
constexpr uintptr_t kCodeSpan = 32u << 20;

void crash_handler(int sig, siginfo_t *si, void *ctx)
{
    static volatile int s_in_crash = 0;
    if (s_in_crash++) {   /* a fault inside the report itself: let the first one through */
        signal(sig, SIG_DFL);
        return;
    }
    evo_bt("jelly5: CRASH signal=%d addr=%p", sig, si ? si->si_addr : nullptr);
    /* Where: the faulting instruction and the code addresses on the stack, as
     * offsets into the app (llvm-symbolizer --obj=build/llvm-pie.elf 0x...). An
     * abort's own address is inside abort(); its callers are on the stack. Only
     * this thread's stack is read (its bounds from pthread), never past its top. */
    const uintptr_t lo = (uintptr_t)__ehdr_start, hi = lo + kCodeSpan;
    if (ctx && lo) {
        const ucontext_t *uc = (const ucontext_t *)ctx;
        const uintptr_t rip = (uintptr_t)uc->uc_mcontext.mc_rip;
        const uintptr_t rsp = (uintptr_t)uc->uc_mcontext.mc_rsp;
        uintptr_t top = 0;
        pthread_attr_t attr;
        void *base = nullptr;
        size_t size = 0;
        if (pthread_attr_init(&attr) == 0) {
            if (pthread_attr_get_np(pthread_self(), &attr) == 0 && pthread_attr_getstack(&attr, &base, &size) == 0)
                top = (uintptr_t)base + size;
            pthread_attr_destroy(&attr);
        }
        char line[512];
        int n = std::snprintf(line, sizeof line, "jelly5: crash at %s%#lx; stack:", rip >= lo && rip < hi ? "+" : "",
                              (unsigned long)(rip >= lo && rip < hi ? rip - lo : rip));
        if (rsp && top > rsp) {
            const uintptr_t *sp = (const uintptr_t *)rsp;
            const size_t words = std::min<size_t>(1024, (top - rsp) / sizeof(uintptr_t));
            for (size_t i = 0, found = 0; i < words && found < 24 && n < (int)sizeof line - 16; i++)
                if (sp[i] >= lo && sp[i] < hi) {
                    n += std::snprintf(line + n, sizeof line - n, " +%#lx", (unsigned long)(sp[i] - lo));
                    found++;
                }
        } else {
            n += std::snprintf(line + n, sizeof line - n, " (bounds unknown)");
        }
        evo_bt("%s", line);
    }
    evo_boot_log_flush();
    signal(sig, SIG_DFL);   /* re-fault so the kernel writes its crash report */
}

void install_crash_handler()
{
    struct sigaction sa;
    std::memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGABRT, &sa, nullptr);
}

int init_hardware()
{
    evo_vdec_probe();
    evo_adec_native_probe();
    evo_hw_probe();

    if (evo_agc_runtime_init(evo::DisplayWidth, evo::DisplayHeight, 0) != 0) {
        evo_bt("jelly5: display init failed");
        return -1;
    }
    evo_agc_runtime_get_size(&evo::DisplayWidth, &evo::DisplayHeight);
    evo_agc_runtime_frame_begin();
    evo_agc_runtime_present();
    evo_bt("jelly5: display %dx%d hdr=%d 120hz=%d", evo::DisplayWidth, evo::DisplayHeight,
           evo_agc_runtime_is_display_hdr(), evo_agc_runtime_supports_120hz());
    sceSystemServiceHideSplashScreen();

    av_log_set_callback(av_log_to_boot_log);
    av_log_set_level(AV_LOG_WARNING);
    avformat_network_init();
    evo_direct_mem_init(kDirectMemPool);

    sceUserServiceInitialize(nullptr);
    scePadInit();
    int users[4] = {0};
    sceUserServiceGetLoginUserIdList(users);
    g_ps5_user_id = s_user = users[0];
    evo_bt("jelly5: user %d", users[0]);
    nuvio_player_init(users[0]);
    jelly5_vr_probe(users[0], nullptr);   /* logs what Hmd2 sees (a headset or not) */
    return 0;
}

/* ---- signing in --------------------------------------------------------------------- */
void request_gate(Gate kind, const std::string &server = std::string(), const std::string &user = std::string(),
                  bool can_cancel = false, bool known_server = false)
{
    std::lock_guard<std::mutex> g(s_state.lock);
    s_state.gate = {kind, server, user, can_cancel, known_server};
    s_state.phase = Phase::Gate;
}

/* The hero's titles are cached per user between launches: the server's random
 * pick takes over a second, so a start shows the last pick at once and fetches
 * the next one behind it. */
std::string hero_file(const std::string &user_id) { return "/download0/jelly5/hero-" + user_id + ".json"; }
std::string hero_file(const jf::Client &c) { return hero_file(c.user_id()); }

/* Saves (home and hero) one at a time, each only while its session is current;
 * end_account removes the files under it too, so none comes back after. */
std::mutex s_home_save_lock;

std::string read_file(const std::string &path)
{
    std::string out;
    if (FILE *f = std::fopen(path.c_str(), "rb")) {
        char buf[16384];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0 && out.size() < (4u << 20))
            out.append(buf, n);
        std::fclose(f);
    }
    return out;
}

void write_file(const std::string &path, const std::string &data)
{
    mkdir("/download0/jelly5", 0777);
    const std::string tmp = path + ".tmp";
    if (FILE *f = std::fopen(tmp.c_str(), "wb")) {
        const bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
        std::fclose(f);
        if (ok)
            std::rename(tmp.c_str(), path.c_str());
    }
}

void refresh_hero_cache(jf::Client &c, unsigned session, std::vector<jf::Item> *out)
{
    std::string raw;
    std::vector<jf::Item> fresh = c.featured(6, &raw);
    if (!fresh.empty()) {
        std::lock_guard<std::mutex> g(s_home_save_lock);
        if (session == s_session)   /* (not after a sign-out removed the file) */
            write_file(hero_file(c), raw);
    }
    if (out)
        *out = std::move(fresh);
}

/* Loads the home rows, all requests in parallel. With keep_hero the featured
 * titles are kept (a refresh after playback only needs the rows). */
bool draw_connection(double now);   /* below: the note when the server is out of reach */
/* Its state, for s_client: the note shows; when it last said "Tilkoblet igjen".
 * switch_to starts them over (a new client, its own count). */
bool s_conn_down = false;
double s_conn_back_at = -10;

/* "00.001.001" or "v0.1.1" as one comparable number (major, minor, patch). */
long version_number(const std::string &v)
{
    int a = 0, b = 0, c = 0;
    std::sscanf(v.c_str() + (v[0] == 'v' ? 1 : 0), "%d.%d.%d", &a, &b, &c);
    return a * 1000000L + b * 1000L + c;
}

/* Opt-in (Innstillinger: Se etter oppdateringer): once a launch, ask GitHub for
 * the latest release and say so when there is a newer one. The only request
 * Jelly5 makes that is not to the Jellyfin server, and only when turned on. */
void check_for_update()
{
    static bool asked = false;
    if (asked || !settings::get().local.check_updates)
        return;
    asked = true;
    jelly5::spawn([] {
        const jf::HttpResponse r =
            jf::http_request("GET", "https://api.github.com/repos/02dnot/Jelly5/releases/latest",
                             {"Accept: application/vnd.github+json", "User-Agent: Jelly5/" JELLY5_VERSION}, "", 10);
        if (!r.ok())
            return;
        cJSON *j = cJSON_Parse(r.body.c_str());
        const cJSON *tag = cJSON_GetObjectItemCaseSensitive(j, "tag_name");
        const std::string latest = cJSON_IsString(tag) && tag->valuestring ? tag->valuestring : "";
        cJSON_Delete(j);
        evo_bt("jelly5: latest release %s, this is %s", latest.c_str(), JELLY5_VERSION);
        if (!latest.empty() && version_number(latest) > version_number(JELLY5_VERSION)) {
            char msg[160];
            std::snprintf(msg, sizeof msg, T("Jelly5 %s er tilgjengelig – se GitHub"), latest.c_str());
            notify(msg);
        }
    });   /* no thread: not asked this launch */
}

/* The home screen's ingredients: the server's answers as they came, kept per user
 * (home-<user>.json) so the next start shows the same screen at once, before the
 * server is asked again (it takes seconds over favourites and Next up). No token
 * is in them: item lists only. */
struct HomeRaw {
    std::string resume, next, favorites, views;
    std::vector<jf::Item> live;   /* "Direkte nå": what airs changes by the minute, so never saved */
    std::vector<std::string> sections;
    std::vector<std::pair<std::string, std::string>> latest;   /* library id, its answer */
};

std::string home_file(const std::string &user_id) { return "/download0/jelly5/home-" + user_id + ".json"; }
std::string home_file(const jf::Client &c) { return home_file(c.user_id()); }

/* The fresh rows are in (not only the saved ones): the tabs may load behind them. */
std::atomic<bool> s_home_fresh{false};
std::array<bool, 3> s_tabs_shown{};   /* Filmer, Serier, Musikk on the top bar (apply_views) */
/* Only the newest load's answers are saved (loads overlap: a favourite toggled
 * twice, a return from playback). */
std::atomic<unsigned> s_home_load_seq{0};
/* The saved screen as show_saved_home read it, for load_home right after (one read
 * of the file at start, not two). Taken once; for that user only. */
std::mutex s_home_read_lock;
HomeRaw s_home_read;
std::string s_home_read_for;

void save_home(const jf::Client &c, const HomeRaw &r)
{
    cJSON *j = cJSON_CreateObject();
    cJSON_AddNumberToObject(j, "v", 1);
    cJSON_AddStringToObject(j, "resume", r.resume.c_str());
    cJSON_AddStringToObject(j, "next", r.next.c_str());
    cJSON_AddStringToObject(j, "favorites", r.favorites.c_str());
    cJSON_AddStringToObject(j, "views", r.views.c_str());
    cJSON *sec = cJSON_AddArrayToObject(j, "sections");
    for (const std::string &x : r.sections)
        cJSON_AddItemToArray(sec, cJSON_CreateString(x.c_str()));
    cJSON *lat = cJSON_AddArrayToObject(j, "latest");
    for (const auto &l : r.latest) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", l.first.c_str());
        cJSON_AddStringToObject(o, "raw", l.second.c_str());
        cJSON_AddItemToArray(lat, o);
    }
    if (char *text = cJSON_PrintUnformatted(j)) {
        write_file(home_file(c), text);
        cJSON_free(text);
    }
    cJSON_Delete(j);
}

bool read_home(const jf::Client &c, HomeRaw *r)
{
    cJSON *j = cJSON_Parse(read_file(home_file(c)).c_str());
    if (!j)
        return false;
    auto str = [&](const char *k) {
        const char *v = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, k));
        return std::string(v ? v : "");
    };
    const bool ok = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(j, "v")) == 1;
    if (ok) {
        r->resume = str("resume");
        r->next = str("next");
        r->favorites = str("favorites");
        r->views = str("views");
        const cJSON *x;
        cJSON_ArrayForEach(x, cJSON_GetObjectItemCaseSensitive(j, "sections"))
            if (cJSON_IsString(x))
                r->sections.push_back(x->valuestring);
        cJSON_ArrayForEach(x, cJSON_GetObjectItemCaseSensitive(j, "latest")) {
            const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(x, "id"));
            const char *raw = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(x, "raw"));
            if (id && raw)
                r->latest.push_back({id, raw});
        }
    }
    cJSON_Delete(j);
    return ok && !r->views.empty();
}

/* Rows for video libraries; music opens from Biblioteker. Books and photos are not here. */
bool video_library(const jf::Item &v)
{
    const std::string &t = v.collection_type;
    return t == "movies" || t == "tvshows" || t == "homevideos" || t == "musicvideos" || t == "boxsets" ||
           t.empty();
}

/* A "Nylig lagt til" row per video library, unless the user left it out (Jellyfin:
 * Innstillinger -> Hjem). */
bool has_latest(const jf::Client &c, const jf::Item &v)
{
    const std::vector<std::string> &excluded = c.latest_excludes();
    return video_library(v) && v.collection_type != "boxsets" &&
           std::find(excluded.begin(), excluded.end(), v.id) == excluded.end();
}

/* The home screen from the server's answers (fresh, or saved from the last time). */
ui::HomeModel build_home(jf::Client &c, const HomeRaw &raw, std::vector<jf::Item> hero, std::vector<jf::Item> *views_out)
{
    std::vector<jf::Item> resume = c.items_of(raw.resume), next = c.items_of(raw.next),
                          mylist = c.items_of(raw.favorites), views = c.items_of(raw.views);
    bool has_music = false;
    for (const jf::Item &v : views)
        has_music = has_music || v.collection_type == "music";
    /* Biblioteker: what no tab covers (home videos, mixed, collections; playlists when
     * there is no Musikk tab). Books, photos and Live TV are not here. */
    auto untabbed = [&](const jf::Item &v) {
        const std::string &t = v.collection_type;
        return t == "homevideos" || t == "musicvideos" || t == "boxsets" || t.empty() ||
               (t == "playlists" && !has_music);
    };
    std::vector<ui::HomeRow> latest;
    for (const jf::Item &v : views)
        if (has_latest(c, v))
            for (const auto &l : raw.latest)
                if (l.first == v.id) {
                    ui::HomeRow r{T("Nylig lagt til i ") + v.name, c.items_of(l.second), false,
                                  ui::HomeRow::Latest};
                    r.library = v.id;   /* (it goes on as the viewer scrolls: load_more_latest) */
                    r.library_type = v.collection_type;
                    r.first = (int)r.items.size();
                    latest.push_back(std::move(r));
                }

    ui::HomeModel m;
    m.hero = std::move(hero);
    using Row = ui::HomeRow;
    if (!resume.empty()) m.rows.push_back({T("Fortsett å se"), std::move(resume), true, Row::Resume});
    if (!next.empty()) m.rows.push_back({T("Neste episode"), std::move(next), true, Row::NextUp});
    if (!raw.live.empty()) m.rows.push_back({T("Direkte nå"), raw.live, true, Row::LiveNow});
    if (!mylist.empty()) m.rows.push_back({T("Min liste"), std::move(mylist), false, Row::MyList});
    for (auto &l : latest)
        if (!l.items.empty())
            m.rows.push_back(std::move(l));
    std::vector<jf::Item> libs;
    for (const jf::Item &v : views)
        if (untabbed(v))
            libs.push_back(v);
    {   /* recommendations and genres from the last time they loaded (load_extras) */
        std::lock_guard<std::mutex> g(s_state.lock);
        for (const Row &r : s_state.model.rows)
            if (r.kind == Row::Recommended || r.kind == Row::Genre)
                m.rows.push_back(r);
    }
    if (!libs.empty())
        m.rows.push_back({T("Biblioteker"), std::move(libs), false, Row::Libraries});
    /* The user's own order from Jellyfin (Settings -> Home), when they set one:
     * its sections in that order, the ones left out hidden; ours (Min liste,
     * recommendations, genres) after them; Biblioteker always, as it is the way
     * to what no tab covers. */
    if (!raw.sections.empty()) {
        std::vector<Row> ordered;
        auto take = [&](Row::Kind kind) {
            for (auto it = m.rows.begin(); it != m.rows.end();)
                if (it->kind == kind) {
                    ordered.push_back(std::move(*it));
                    it = m.rows.erase(it);
                } else {
                    ++it;
                }
        };
        for (const std::string &sec : raw.sections) {
            if (sec == "resume") take(Row::Resume);
            else if (sec == "nextup") take(Row::NextUp);
            else if (sec == "latestmedia") take(Row::Latest);
            else if (sec == "smalllibrarytiles" || sec == "librarybuttons") take(Row::Libraries);
            else if (sec == "livetv") take(Row::LiveNow);
        }
        for (auto it = m.rows.begin(); it != m.rows.end();)   /* Jellyfin's, left out: hidden */
            if (it->kind == Row::Resume || it->kind == Row::NextUp || it->kind == Row::Latest)
                it = m.rows.erase(it);
            else
                ++it;
        for (Row &r : m.rows)
            ordered.push_back(std::move(r));
        m.rows = std::move(ordered);
    }
    if (views_out)
        *views_out = std::move(views);
    return m;
}

/* A refresh brings each "Nylig lagt til" row's first answer again: the pages the
 * viewer had scrolled into stay after it, so a return from playback keeps the place.
 * Only the pages: what the old first answer had and the new one has not (watched
 * since, deleted) is gone. Caller holds s_state.lock. */
void keep_latest_pages(ui::HomeModel &m, const ui::HomeModel &old)
{
    for (ui::HomeRow &r : m.rows) {
        if (r.library.empty())
            continue;
        for (const ui::HomeRow &o : old.rows)
            if (o.library == r.library && o.next > 0) {
                const size_t from = std::min(o.items.size(), (size_t)std::max(0, o.first));
                ui::append_new(r, std::vector<jf::Item>(o.items.begin() + from, o.items.end()));
                r.next = o.next;
                r.more = o.more;
            }
    }
}

/* At start: the home screen as it was the last time, at once (signed in, before the
 * server is asked); load_home then replaces it in place. */
bool show_saved_home(jf::Client &c, unsigned session)
{
    HomeRaw raw;
    if (!read_home(c, &raw))
        return false;
    {
        std::lock_guard<std::mutex> g(s_home_read_lock);
        s_home_read = raw;
        s_home_read_for = c.user_id();
    }
    std::vector<jf::Item> views;
    ui::HomeModel m = build_home(c, raw, c.featured_from(read_file(hero_file(c)), 6), &views);
    std::lock_guard<std::mutex> g(s_state.lock);
    if (session != s_session || s_state.phase == Phase::Home)
        return false;
    s_home_fresh = false;   /* (here: an old session's call must not clear the new one's) */
    s_state.model = std::move(m);
    s_state.views = std::move(views);
    s_model_version++;
    s_state.phase = Phase::Home;
    s_state.message.clear();
    startup_mark("home (saved)");
    return true;
}

void load_home(jf::Client &c, unsigned session, bool keep_hero = false)
{
    unsigned seq;
    {
        std::lock_guard<std::mutex> g(s_state.lock);
        if (session != s_session)
            return;
        /* (taken under the lock with the check: a newer number is never an older session's) */
        seq = ++s_home_load_seq;
        /* No hero yet to keep (a full load still on its way, which this one replaces):
         * this one brings it instead. */
        if (s_state.model.hero.empty())
            keep_hero = false;
        if (s_state.phase != Phase::Home) {
            s_state.phase = Phase::Loading;
            s_state.message = T("Henter biblioteket \xE2\x80\xA6");
        }
    }
    std::vector<jf::Item> hero;
    std::vector<std::function<void()>> jobs;   /* (side by side: jelly5::run_all) */
    if (!keep_hero) {
        hero = c.featured_from(read_file(hero_file(c)), 6);
        if (hero.empty())
            jobs.emplace_back([&] { refresh_hero_cache(c, session, &hero); });
        else   /* the next launch's pick (the client outlives every request) */
            jelly5::spawn([&c, session] { refresh_hero_cache(c, session, nullptr); });
    }
    /* One round: the libraries' "Nylig lagt til" are asked alongside the rest, for
     * the libraries of the last time (they rarely change); a new one is asked after. */
    HomeRaw raw, saved;
    std::vector<std::string> ids;
    bool have_saved = false;
    {
        std::lock_guard<std::mutex> g(s_home_read_lock);
        if (s_home_read_for == c.user_id() && !s_home_read.views.empty()) {
            saved = std::move(s_home_read);
            have_saved = true;
        }
        s_home_read = HomeRaw();
        s_home_read_for.clear();
    }
    if (!have_saved)
        have_saved = read_home(c, &saved);
    if (have_saved)
        for (const jf::Item &v : c.items_of(saved.views))
            if (has_latest(c, v))
                ids.push_back(v.id);
    raw.latest.resize(ids.size());
    jobs.emplace_back([&] { c.resume(20, std::string(), &raw.resume); });
    jobs.emplace_back([&] { c.next_up(20, std::string(), &raw.next); });
    jobs.emplace_back([&] { c.views(&raw.views); });
    jobs.emplace_back([&] { c.favorites(30, &raw.favorites); });
    bool sections_ok = false;
    jobs.emplace_back([&] { raw.sections = c.home_sections(&sections_ok); });
    jobs.emplace_back([&] {   /* Live TV: once per session whether there is any, then what airs */
        if (livetv::check())
            raw.live = c.channels(0, 24, true).items;
    });
    for (size_t i = 0; i < ids.size(); i++) {
        raw.latest[i].first = ids[i];
        auto *slot = &raw.latest[i].second;
        const std::string id = ids[i];
        jobs.emplace_back([&c, slot, id] { c.latest(id, 20, slot); });
    }
    jelly5::run_all(jobs);
    jobs.clear();
    for (const jf::Item &v : c.items_of(raw.views))
        if (has_latest(c, v) && std::find(ids.begin(), ids.end(), v.id) == ids.end())
            raw.latest.push_back({v.id, std::string()});
    for (auto &l : raw.latest)
        if (std::find(ids.begin(), ids.end(), l.first) == ids.end()) {
            auto *slot = &l.second;
            const std::string id = l.first;
            jobs.emplace_back([&c, slot, id] { c.latest(id, 20, slot); });
        }
    jelly5::run_all(jobs);

    if (keep_hero) {
        std::lock_guard<std::mutex> g(s_state.lock);
        hero = s_state.model.hero;
    }
    /* A request that failed (no answer at all; an empty row is an answer) keeps what
     * the saved screen had: a slow moment must not empty a row, now or next start. */
    bool fresh = false;
    auto keep = [&](std::string &got, const std::string &had) {
        if (!got.empty())
            fresh = true;
        else if (have_saved)
            got = had;
    };
    keep(raw.resume, saved.resume);
    keep(raw.next, saved.next);
    keep(raw.favorites, saved.favorites);
    keep(raw.views, saved.views);
    if (!sections_ok && have_saved)   /* (empty is an answer too: the default order) */
        raw.sections = saved.sections;
    for (auto &l : raw.latest)
        for (const auto &s : saved.latest)
            if (l.first == s.first)
                keep(l.second, s.second);
    if (!fresh && !have_saved)
        evo_bt("jelly5: the home rows did not load");
    std::vector<jf::Item> views;
    ui::HomeModel m = build_home(c, raw, std::move(hero), &views);
    if (fresh) {   /* (the server answered: the next start shows this) */
        std::lock_guard<std::mutex> g(s_home_save_lock);
        if (seq == s_home_load_seq && session == s_session)
            save_home(c, raw);
    }
    std::lock_guard<std::mutex> g(s_state.lock);
    if (session != s_session || seq != s_home_load_seq)
        return;   /* the account changed while this loaded, or a newer load publishes */
    keep_latest_pages(m, s_state.model);
    s_state.model = std::move(m);
    s_state.views = std::move(views);
    s_model_version++;
    s_state.phase = Phase::Home;
    s_home_fresh = fresh || !have_saved;
    startup_mark("home rows");
    s_state.message.clear();
}

/* Jellyfin's recommendations ("Fordi du så ...") and a few genres, under the
 * rows. The server takes seconds over recommendations, so the home screen
 * never waits for them: they are added when they arrive. Genres are picked
 * once per session (rows should not reshuffle while browsing). */
/* TMDB's English genre names (what Jellyfin's metadata usually carries) in the
 * interface's language: the Norwegian below, the others through T(). */
std::string genre_title(const std::string &g)
{
    if (i18n::lang() == i18n::Lang::English)
        return g;
    static const std::map<std::string, std::string> no = {
        {"Action", "Action"}, {"Adventure", "Eventyr"}, {"Action & Adventure", "Action og eventyr"},
        {"Animation", "Animasjon"}, {"Comedy", "Komedie"}, {"Crime", "Krim"}, {"Documentary", "Dokumentar"},
        {"Drama", "Drama"}, {"Family", "Familie"}, {"Fantasy", "Fantasy"}, {"History", "Historie"},
        {"Horror", "Skrekk"}, {"Kids", "Barn"}, {"Music", "Musikk"}, {"Mystery", "Mysterier"},
        {"Reality", "Reality"}, {"Romance", "Romantikk"}, {"Science Fiction", "Science fiction"},
        {"Sci-Fi & Fantasy", "Science fiction og fantasy"}, {"Talk", "Talkshow"}, {"Thriller", "Thriller"},
        {"TV Movie", "TV-film"}, {"War", "Krig"}, {"War & Politics", "Krig og politikk"}, {"Western", "Western"},
        {"Soap", "Såpe"}, {"News", "Nyheter"}};
    const auto it = no.find(g);
    return it == no.end() ? g : T(it->second);
}

void load_extras(jf::Client &c, unsigned session)
{
    using Row = ui::HomeRow;
    static std::mutex s_lock;   /* sign-in and a return from playback can both ask */
    std::lock_guard<std::mutex> once(s_lock);
    static std::vector<std::string> s_genres;
    static unsigned s_genres_for = ~0u;
    std::vector<jf::Client::Recommendation> recs;
    std::vector<Row> genre_rows;
    {
        std::lock_guard<std::mutex> g(s_state.lock);
        for (const Row &r : s_state.model.rows)
            if (r.kind == Row::Genre)
                genre_rows.push_back(r);
    }
    static unsigned s_genres_lang = ~0u;
    auto genres = [&] {
        if (s_genres_for != session || s_genres_lang != i18n::generation()) {   /* new session, or new language */
            s_genres_for = session;
            s_genres_lang = i18n::generation();
            s_genres = c.genres();
            std::srand((unsigned)time(nullptr));
            for (size_t i = s_genres.size(); i > 1; i--)
                std::swap(s_genres[i - 1], s_genres[std::rand() % i]);
            if (s_genres.size() > 4)
                s_genres.resize(4);
            genre_rows.clear();
            std::vector<std::vector<jf::Item>> items(s_genres.size());
            std::vector<std::function<void()>> jobs;
            for (size_t i = 0; i < s_genres.size(); i++)
                jobs.emplace_back([&, i] { items[i] = c.genre_items(s_genres[i], 20); });
            jelly5::run_all(jobs);
            for (size_t i = 0; i < s_genres.size(); i++)
                if (items[i].size() >= 6)
                    genre_rows.push_back({genre_title(s_genres[i]), std::move(items[i]), false, Row::Genre});
        }
    };
    jelly5::run_all({[&] { recs = c.recommendations(4, 16); }, genres});   /* side by side */

    std::vector<Row> rows;
    for (auto &r : recs) {
        if (r.items.size() < 4 || r.baseline.empty())
            continue;
        std::string title;
        if (r.type == "SimilarToRecentlyPlayed") title = T("Fordi du så ") + r.baseline;
        else if (r.type == "SimilarToLikedItem") title = T("Fordi du likte ") + r.baseline;
        else if (r.type.find("Director") != std::string::npos) title = T("Regissert av ") + r.baseline;
        else if (r.type.find("Actor") != std::string::npos) title = T("Med ") + r.baseline;
        else continue;
        rows.push_back({title, std::move(r.items), false, Row::Recommended});
    }
    /* A recommendation, a genre, a recommendation ...: variety down the page. */
    std::vector<Row> mixed;
    for (size_t i = 0; i < std::max(rows.size(), genre_rows.size()); i++) {
        if (i < rows.size()) mixed.push_back(std::move(rows[i]));
        if (i < genre_rows.size()) mixed.push_back(genre_rows[i]);
    }

    std::lock_guard<std::mutex> g(s_state.lock);
    if (session != s_session || s_state.phase != Phase::Home)
        return;
    ui::HomeModel m = s_state.model;
    std::vector<Row> base, libraries;
    for (Row &r : m.rows) {
        if (r.kind == Row::Libraries) libraries.push_back(std::move(r));
        else if (r.kind != Row::Recommended && r.kind != Row::Genre) base.push_back(std::move(r));
    }
    m.rows = std::move(base);
    for (Row &r : mixed) m.rows.push_back(std::move(r));
    for (Row &r : libraries) m.rows.push_back(std::move(r));
    s_state.model = std::move(m);
    s_model_version++;
}

/* Seerr's tab: what is trending, popular and coming, and the viewer's own
 * requests, all asked for side by side (off the main thread). */
/* Seerr's titles as the tab's items. Titles the library has are Jellyfin's own
 * items (fetched in one request): their card art, backdrop and logo, and they
 * open the library's page; Seerr has one TMDB backdrop per title. */
std::vector<jf::Item> discover_items(const std::vector<seerr::Title> &list)
{
    auto id_key = [](std::string id) {
        id.erase(std::remove(id.begin(), id.end(), '-'), id.end());
        for (char &ch : id)
            ch = (char)std::tolower((unsigned char)ch);
        return id;
    };
    std::map<std::string, jf::Item> owned;
    if (jf::Client *jc = s_client) {
        std::set<std::string> ids;
        for (const seerr::Title &t : list)
            if (!t.jellyfin_id.empty())
                ids.insert(id_key(t.jellyfin_id));
        if (!ids.empty()) {
            std::string filter = "&Ids=";
            for (const std::string &id : ids)
                filter += (filter.size() > 5 ? "," : "") + id;
            for (const jf::Item &it : jc->library("", "Movie,Series", "SortName", false, 0, (int)ids.size(), filter).items)
                owned[id_key(it.id)] = it;
        }
    }
    std::vector<jf::Item> out;
    for (const seerr::Title &t : list) {
        auto own = t.jellyfin_id.empty() ? owned.end() : owned.find(id_key(t.jellyfin_id));
        if (own != owned.end()) {   /* the library's item, still saying where it stands (available, partly) */
            jf::Item it = own->second;
            it.ext.status = (int)t.status;
            it.ext.tmdb_ref = t.id;   /* the status register and "Mine forespørsler" find it by this */
            out.push_back(std::move(it));
        } else {
            /* Not in what this account can see (a library it isn't given, another
             * server, a failed lookup): Seerr's own page, never a server page for an id
             * this account can't open. */
            out.push_back(seerr_service::to_item(t));
            out.back().ext.unseen = !out.back().ext.jellyfin_id.empty();
            out.back().ext.jellyfin_id.clear();
        }
    }
    return out;
}

/* The next page of one of Seerr's lists on its tab, appended to its row. */
void load_more_discover(unsigned session, int shelf, int page)
{
    {
        std::lock_guard<std::mutex> g(s_state.lock);
        if (session != s_session || s_state.discover_more_loading || now_s() < s_state.discover_more_retry_at)
            return;
        s_state.discover_more_loading = true;
    }
    const bool started = jelly5::spawn([session, shelf, page] {
        using Shelf = seerr::Client::Shelf;
        const Shelf shelves[] = {Shelf::Trending, Shelf::PopularMovies, Shelf::PopularTv, Shelf::UpcomingMovies,
                                 Shelf::UpcomingTv};
        std::vector<jf::Item> items;
        int pages = 0;   /* Seerr's total: the end of the list (not what was hidden of a page) */
        bool ok = false;
        if (std::shared_ptr<seerr::Client> c = seerr_service::client()) {
            items = discover_items(seerr_service::visible(c->discover(shelves[shelf], page, &pages)));
            const int st = c->last_status();
            ok = st >= 200 && st < 300;
            if (st == 401 || st == 403)
                seerr_service::session_lost(c.get());   /* as load_discover: sign in again */
        }
        std::lock_guard<std::mutex> g(s_state.lock);
        if (session != s_session)
            return;   /* (the flag is the new session's now: reset_screens cleared it) */
        s_state.discover_more_loading = false;
        for (ui::HomeRow &r : s_state.discover.rows) {
            if (r.shelf != shelf || r.page + 1 != page)
                continue;
            std::set<std::string> have;   /* a title can move up a page between two loads */
            for (const jf::Item &it : r.items)
                have.insert(it.id + "/" + std::to_string(it.ext.tmdb_id));
            if (!ok) {   /* failed: the row stays as it was; asked again in five seconds */
                s_state.discover_more_retry_at = now_s() + 5.0;
                break;
            }
            std::vector<jf::Item> added;
            for (jf::Item &it : items)
                if (have.insert(it.id + "/" + std::to_string(it.ext.tmdb_id)).second) {
                    r.items.push_back(it);
                    added.push_back(std::move(it));
                }
            r.page = page;
            r.more = page < pages;
            /* The screen takes only these (no copy of the whole model on the render
             * thread, where it was a hitch as the rows grew). */
            s_state.discover_appends.push_back({shelf, page, r.more, std::move(added)});
            s_discover_appended++;
        }
    });
    if (!started) {   /* no thread: try again on a later frame */
        std::lock_guard<std::mutex> g(s_state.lock);
        s_state.discover_more_loading = false;
    }
}

/* The next page of a "Nylig lagt til" row on Home: the library's titles newest
 * first, past the first answer (/Items/Latest), appended to its row. */
void load_more_latest(unsigned session, const std::string &library, const std::string &type, int start)
{
    jf::Client *c;
    {
        std::lock_guard<std::mutex> g(s_state.lock);
        if (session != s_session || s_state.latest_more_loading || now_s() < s_state.latest_more_retry_at)
            return;
        s_state.latest_more_loading = true;
        c = s_client;
    }
    const bool started = jelly5::spawn([c, session, library, type, start] {
        jf::Page page = c->latest_page(library, type, start, 30);
        std::lock_guard<std::mutex> g(s_state.lock);
        if (session != s_session)
            return;   /* (the flag is the new session's now: reset_screens cleared it) */
        s_state.latest_more_loading = false;
        if (!page.ok) {   /* failed: the row stays as it was; asked again in five seconds */
            s_state.latest_more_retry_at = now_s() + 5.0;
            return;
        }
        const bool more = !page.items.empty() && start + (int)page.items.size() < page.total;
        for (ui::HomeRow &r : s_state.model.rows) {
            if (r.library != library || r.next != start)
                continue;
            ui::append_new(r, page.items);
            r.next = start + (int)page.items.size();
            r.more = more;
            /* The screen takes the page alone (no copy of the whole model on the
             * render thread), as Seerr's rows do. */
            s_state.latest_appends.push_back({library, start, more, page.items});
        }
    });
    if (!started) {   /* no thread: try again on a later frame */
        std::lock_guard<std::mutex> g(s_state.lock);
        s_state.latest_more_loading = false;
    }
}

/* The viewer's own requests, newest first: a request names a title, its page
 * has the rest (looked up side by side, kept in order). state: "tv:123" -> the
 * newest request's state; status: the list's HTTP status (whether the session holds). */
std::vector<seerr::Title> load_mine(seerr::Client &c, std::map<std::string, int> *state, int *status)
{
    const int uid = seerr_service::snapshot().user.id;
    const std::vector<seerr::Request> reqs = c.requests(uid, 12);
    *status = c.last_status();
    std::vector<const seerr::Request *> unique;   /* a series asked for season by season: once */
    std::set<std::string> seen;
    for (const seerr::Request &rq : reqs) {
        const std::string key = (rq.tv ? "tv:" : "movie:") + std::to_string(rq.tmdb_id);
        if (seen.insert(key).second) {
            unique.push_back(&rq);
            (*state)[key] = (int)rq.status;   /* the newest request's (Seerr lists them newest first) */
        }
    }
    std::vector<seerr::Detail> found(unique.size());
    std::vector<std::function<void()>> jobs;
    for (size_t i = 0; i < unique.size(); i++)
        jobs.push_back([&, i] {
            const seerr::Request &rq = *unique[i];
            if (!(rq.tv ? c.tv(rq.tmdb_id, &found[i]) : c.movie(rq.tmdb_id, &found[i])))
                found[i].title.id = 0;
        });
    jelly5::run_all(jobs);
    std::vector<seerr::Title> out;
    for (const seerr::Detail &d : found)
        if (d.title.id > 0)
            out.push_back(d.title);
    return out;
}

/* "Mine forespørsler" as a row of the tab, each card with its request's state. */
ui::HomeRow mine_row(const std::vector<seerr::Title> &mine, const std::map<std::string, int> &state)
{
    ui::HomeRow r;
    r.title = T("Mine forespørsler");
    r.kind = ui::HomeRow::Latest;
    r.shelf = -1;
    r.items = discover_items(mine);
    for (jf::Item &it : r.items) {
        const auto st = state.find((it.type == "Series" ? "tv:" : "movie:") +
                                   std::to_string(it.external() ? it.ext.tmdb_id : it.ext.tmdb_ref));
        if (st != state.end())
            it.ext.request = st->second;
    }
    return r;
}

/* After a request or a withdrawal: only "Mine forespørsler" is read again (the
 * other rows keep their pages; their chips follow the status register). */
void refresh_mine(unsigned session)
{
    if (!seerr_service::available())
        return;
    jelly5::spawn([session] {
        std::shared_ptr<seerr::Client> c = seerr_service::client();
        if (!c)
            return;
        std::map<std::string, int> state;
        int status = 0;
        const std::vector<seerr::Title> mine = load_mine(*c, &state, &status);
        if (status == 401 || status == 403) {
            seerr_service::session_lost(c.get());
            return;
        }
        if (status < 200 || status >= 300)
            return;   /* the row stays as it was */
        ui::HomeRow row = mine_row(mine, state);
        std::lock_guard<std::mutex> g(s_state.lock);
        if (session != s_session || s_state.discover.rows.empty())
            return;   /* not loaded yet: the whole tab comes with it */
        std::vector<ui::HomeRow> &rows = s_state.discover.rows;
        auto at = std::find_if(rows.begin(), rows.end(), [](const ui::HomeRow &r) { return r.shelf == -1; });
        if (at != rows.end()) {
            if (mine.empty())
                rows.erase(at);
            else
                *at = std::move(row);
        } else if (!mine.empty()) {   /* after "Trender nå", as load_discover puts it */
            const bool trending = rows.front().shelf == 0;
            rows.insert(rows.begin() + (trending ? 1 : 0), std::move(row));
        }
        s_discover_version++;
    });
}

void load_discover(unsigned session)
{
    std::shared_ptr<seerr::Client> c = seerr_service::client();
    {
        std::lock_guard<std::mutex> g(s_state.lock);
        if (session != s_session || s_state.discover_loading)
            return;
        s_state.discover_loading = true;
        s_state.discover_failed = false;
    }
    using Shelf = seerr::Client::Shelf;
    const Shelf shelves[] = {Shelf::Trending, Shelf::PopularMovies, Shelf::PopularTv, Shelf::UpcomingMovies,
                             Shelf::UpcomingTv};
    std::vector<seerr::Title> lists[5], mine;
    int pages[5] = {0, 0, 0, 0, 0};   /* each list's totalPages (0: not said) */
    std::map<std::string, int> mine_state;   /* "tv:123" -> its request's state */
    if (c) {
        seerr_service::load_genres();
        std::atomic<bool> lost{false};   /* a 401/403 on any of them (each reads its own call's status) */
        auto note = [&] {
            const int st = c->last_status();
            if (st == 401 || st == 403)
                lost = true;
        };
        std::vector<std::function<void()>> jobs;
        for (int i = 0; i < 5; i++)
            jobs.push_back([&, i] {
                lists[i] = seerr_service::visible(c->discover(shelves[i], 1, &pages[i]));
                note();
            });
        jobs.push_back([&] {
            int st = 0;
            mine = load_mine(*c, &mine_state, &st);
            if (st == 401 || st == 403)
                lost = true;
        });
        jelly5::run_all(jobs);   /* side by side; a job without a thread runs here */
        if (lost)
            seerr_service::session_lost(c.get());
    }
    ui::HomeModel m;
    auto row = [&](const char *title, const std::vector<seerr::Title> &list, int shelf) {
        if (list.empty())
            return;
        ui::HomeRow r;
        r.title = title;
        r.kind = ui::HomeRow::Latest;
        r.shelf = shelf;
        r.more = pages[shelf] != 1;   /* one page in all: nothing to ask for at its end */
        r.items = discover_items(list);
        m.rows.push_back(std::move(r));
    };
    row(T("Trender nå"), lists[0], 0);
    if (!mine.empty())   /* second, as Seerr's own page (only when there are any) */
        m.rows.push_back(mine_row(mine, mine_state));
    row(T("Populære filmer"), lists[1], 1);
    row(T("Populære serier"), lists[2], 2);
    row(T("Kommende filmer"), lists[3], 3);
    row(T("Kommende serier"), lists[4], 4);
    bool again;
    {
        std::lock_guard<std::mutex> g(s_state.lock);
        if (session != s_session)
            return;   /* (the flags are the new session's now: reset_screens cleared them) */
        s_state.discover_loading = false;
        again = s_state.discover_again;
        s_state.discover_again = false;
        s_state.discover_failed = m.rows.empty();
        if (!m.rows.empty()) {   /* a failed reload keeps what was there, and is tried again */
            s_state.discover = std::move(m);
            s_state.discover_at = now_s();
        }
        s_discover_version++;   /* either way the tab redraws (its "Henter …" ends) */
    }
    if (again)   /* e.g. the language was cycled past another one while this loaded */
        load_discover(session);
}

/* Loads Seerr's tab when it is due: never loaded this session, or older than
 * max_age seconds (each time the tab opens), or forced (the language changed). */
void refresh_discover(double max_age, bool force = false)
{
    if (!seerr_service::available())
        return;
    {
        std::lock_guard<std::mutex> g(s_state.lock);
        if (s_state.discover_loading) {
            s_state.discover_again = s_state.discover_again || force;   /* what loads now may be stale */
            return;
        }
        if (!force && s_state.discover_at >= 0 && now_s() - s_state.discover_at < max_age)
            return;
    }
    const unsigned session = s_session;
    jelly5::spawn([session] { load_discover(session); });   /* no thread: the tab's next opening tries again */
}

/* Saves an account; when its server answered at a new address, its Seerr
 * settings move there with its accounts. */
void remember_account(const accounts::Account &a)
{
    for (const std::string &from : accounts::remember(a))
        seerr_service::move_server(from, a.server);
}

/* A plain-http address with a private IPv4 host (a server on this network, found
 * or typed by its LAN address): the only kind a moved server is followed from or to. */
bool lan_http(const std::string &url)
{
    if (url.compare(0, 7, "http://") != 0)
        return false;
    const std::string host = url.substr(7, url.find_first_of(":/", 7) - 7);
    int b[4];
    char tail;
    if (std::sscanf(host.c_str(), "%d.%d.%d.%d%c", &b[0], &b[1], &b[2], &b[3], &tail) != 4)
        return false;
    return b[0] == 10 || (b[0] == 192 && b[1] == 168) || (b[0] == 172 && b[1] >= 16 && b[1] < 32);
}

/* Signs in with a saved account (off the main thread): check the token, then
 * preferences, server info and the home rows. A rejected token opens the
 * sign-in on that server again (Quick Connect first); an unreachable server is
 * retried until the account changes. */
void use_account(jf::Client &c, unsigned session, accounts::Account a)
{
    set_phase(Phase::Connecting, T("Kobler til ") + (a.server_name.empty() ? a.server : a.server_name) + " \xE2\x80\xA6");
    while (session == s_session) {
        /* What kind of server it is, asked before the token is: an account saved by
         * an older Jelly5 (no "kind"), or rewritten by one, may say Jellyfin for an
         * Emby, and the check would then ask Emby a Jellyfin route (2026-10-07).
         * Nothing uses this session's client before this (it is Connecting). */
        std::string name, version, id;
        jf::Kind kind = c.kind();
        /* Within 10 s, so a server that has gone (or moved) says so well before two
         * full request timeouts (a slow server or network still gets its time). A server that answers with an HTTP
         * error (a proxy that hides this route) is there: its token is still checked. */
        const bool answered = c.public_info(&name, &version, &id, &kind, 10);
        const bool reached = answered || c.last_error().find(" -> 0 ") == std::string::npos;
        /* The kind is trusted only from a real server's answer (one with its version),
         * not from any JSON a proxy or a sign-in gate may give that route. */
        const bool knows_kind = answered && !version.empty();
        if (knows_kind && kind != c.kind()) {
            evo_bt("jelly5: %s is %s, the account said %s", a.server_name.c_str(), jf::kind_key(kind), jf::kind_key(c.kind()));
            c.set_kind(kind);
        }
        if (reached && c.validate()) {
            if (session != s_session)
                return;   /* switched away meanwhile: leave "last account" and prefs alone */
            livetv::attach(&c);   /* (asked with the home rows whether there is any) */
            a.user_name = c.user_name();
            a.image_tag = c.user_image_tag();
            if (!name.empty())   /* renamed; an answer without them keeps what was saved */
                a.server_name = name;
            if (!id.empty())     /* saved before the Id was kept */
                a.server_id = id;
            if (knows_kind)      /* (the next session's client is made for it) */
                a.kind = jf::kind_key(kind);
            remember_account(a);   /* (also the last used) */
            settings::use_server(a.server_id.empty() ? a.server : a.server_id);   /* its quality cap */
            settings::load_server(c, [session] { return session == s_session; });
            /* Seerr, when this account has it on: before the home rows (its settings
             * would read as off, and changes to them be dropped, until then). */
            if (session == s_session)
                seerr_service::attach(&c);
            c.check_subtitle_search();
            {
                std::lock_guard<std::mutex> g(s_state.lock);
                s_state.server_name = name;
                s_state.server_version = version;
            }
            startup_mark("signed in");
            evo_bt("jelly5: signed in as %s on %s %s (%s)", c.user_name().c_str(), name.c_str(), version.c_str(),
                   jf::kind_key(c.kind()));
            show_saved_home(c, session);   /* the last home screen at once; fresh rows replace it */
            load_home(c, session);
            if (session != s_session)
                return;   /* switched away while the rows loaded: the new session's socket and SyncPlay stay */
            /* Controllable from Jellyfin's apps ("Spill på PS5") while this session lasts. */
            remote::start(&c, [session] { return session == s_session; });
            syncplay::attach(&c);
            load_extras(c, session);
            check_for_update();
            return;
        }
        const std::string err = c.last_error();
        evo_bt("jelly5: sign-in check failed: %s", err.c_str());
        if (session != s_session)
            return;   /* the viewer has moved on (○, another account): nothing of this shows */
        /* Not there: a server saved at a plain-http address on this network may
         * answer at a new one (a DHCP lease that changed). Only that case is
         * followed, and only after the new address itself confirms the server's
         * Id: an https or named address is never swapped for one the network
         * offers, so a token never goes to an address the viewer did not pick. */
        if (!reached && !a.server_id.empty() && lan_http(a.server)) {
            for (const jf::FoundServer &f : jf::discover(1500)) {
                if (f.id != a.server_id || f.address == a.server || !lan_http(f.address))
                    continue;
                jf::Client probe(f.address, c.device_id(), c.device_name());
                std::string fid;
                if (!probe.public_info(nullptr, nullptr, &fid, nullptr, 5) || fid != a.server_id || session != s_session)
                    continue;
                evo_bt("jelly5: %s moved to a new address on this network", a.server_name.c_str());
                a.server = f.address;
                remember_account(a);   /* every account on it, and its Seerr settings, move along */
                std::lock_guard<std::mutex> g(s_state.lock);
                s_state.follow = a;
                s_state.follow_set = true;
                s_state.follow_session = session;
                return;
            }
        }
        /* Checked again under the lock that sets the phase: ○ may have opened the
         * profiles meanwhile (the search above takes seconds), and this must not hide them. */
        const std::string failed = T("Får ikke kontakt med ") + (a.server_name.empty() ? a.server : a.server_name) +
                                   T(" \xE2\x80\x93 prøver igjen \xE2\x80\xA6");
        {
            std::lock_guard<std::mutex> g(s_state.lock);
            if (session != s_session)
                return;
            if (err.find("-> 401") != std::string::npos) {   /* (request_gate's, under this lock) */
                s_state.gate = {Gate::Login, a.server, a.user_name, true, true};
                s_state.phase = Phase::Gate;
                return;
            }
            s_state.phase = Phase::Failed;
            s_state.message = failed;
        }
        for (int i = 0; i < 50 && session == s_session; i++)
            usleep(100 * 1000);
    }
}

/* The account to start with, read before the first screens are made. */
accounts::Account s_boot_account;
bool s_boot_has_account = false;
jf::Client *s_boot_client = nullptr;

void *boot(void *)
{
    if (s_boot_has_account)
        use_account(*s_boot_client, 0, s_boot_account);
    else if (!accounts::load().empty())
        request_gate(Gate::Profiles);
    else
        request_gate(Gate::Login, JELLY5_SERVER, "", false);
    return nullptr;
}

/* ---- screens --------------------------------------------------------------------- */
std::unique_ptr<ui::Home> s_home, s_discover;   /* s_discover: Seerr's tab */
std::unique_ptr<ui::Library> s_movies, s_shows, s_music;
std::unique_ptr<ui::LiveTv> s_livetv;
std::unique_ptr<ui::Search> s_search;
std::unique_ptr<ui::SettingsScreen> s_settings;
std::unique_ptr<ui::Profiles> s_profiles;
std::unique_ptr<ui::Login> s_login;
Gate s_gate = Gate::None;
ui::Nav s_nav;
std::vector<std::unique_ptr<ui::Screen>> s_stack;   /* detail pages over the tab */
ui::Screen *s_now_page = nullptr;                   /* the now-playing page, while it is on the stack */
/* The card a page was opened from: the page grows out of it as it comes in. */
struct Origin {
    ui::Screen::Card card;
    const ui::Screen *page = nullptr;
};
Origin s_origin;
ui::Screensaver s_saver;
constexpr double kSaverAfter = 300.0;   /* 5 minutes without a button */

/* The screensaver's slides: every backdrop on the home screen, once. */
std::vector<ui::Screensaver::Slide> saver_slides()
{
    std::vector<ui::Screensaver::Slide> out;
    std::set<std::string> seen;
    std::lock_guard<std::mutex> g(s_state.lock);
    auto add = [&](const jf::Item &it) {
        const std::string url = s_client->image_url(it.backdrop_owner, "Backdrop", it.backdrop_tag, 1920);
        if (url.empty() || !seen.insert(url).second)
            return;
        const bool ep = it.type == "Episode";
        std::string line = it.year ? std::to_string(it.year) : std::string();
        if (!it.genres.empty())
            line += (line.empty() ? "" : "  \xC2\xB7  ") + it.genres[0];
        out.push_back({url, it.backdrop_blurhash, ep ? it.series_name : it.name, line});
    };
    for (const jf::Item &it : s_state.model.hero)
        add(it);
    for (const ui::HomeRow &r : s_state.model.rows)
        if (r.kind != ui::HomeRow::Libraries)
            for (const jf::Item &it : r.items)
                add(it);
    return out;
}
std::vector<jf::Item> s_queue;                      /* what the chosen Play hands over as a queue */
size_t s_queue_start = 0;
int s_tab = ui::Nav::Home;
bool s_nav_focus = false;
int s_nav_tab = ui::Nav::Home;     /* focused tab while s_nav_focus */

/* ---- music behind the menus ------------------------------------------------------------ */
std::atomic<int> s_music_on{0};       /* a track (and its queue) plays headless: its threads */
std::shared_ptr<std::atomic<bool>> s_music_stop;   /* the latest music's own stop (main thread) */
bool s_group_play = false;              /* this Play came from the SyncPlay group: play it here */
/* A queue being found (resolve_play), one at a time: the session it is for, + 1 (0: none).
 * Another account's session is not held up by a lookup still running for the last one. */
std::atomic<unsigned> s_resolving{0};
bool resolving() { return s_resolving == s_session + 1; }
unsigned s_plays = 0;                   /* play() calls (main thread): a found queue older than one is dropped */

/* One playback in the player at a time: a film, the music or a theme song all run
 * on its one static session. Whoever plays holds this from before the headless and
 * stop settings to after its last run, so the next one waits for the last to be
 * out of the player (a stop during an open lands only when the open does). The
 * film takes it with try_lock from the main loop (start_film): never a frame waits. */
std::mutex s_player_lock;

/* Ends the music and waits for its thread to let go of the player. */
/* ---- theme music --------------------------------------------------------------
 * On a film's or series' page its theme song plays quietly in the background
 * (Innstillinger: Temamusikk), as Jellyfin's own apps do; it stops when the page
 * closes or anything else plays. The player runs headless for it on its own
 * thread; s_theme_stop is the latest theme's own stop: set, it never starts or
 * ends where it is. */
std::atomic<bool> s_theme_on{false};
std::shared_ptr<std::atomic<bool>> s_theme_stop;   /* main thread */
std::string s_theme_for;   /* the page whose theme is wanted (main thread) */

/* Stops left in the queue after a theme or the music has ended (a phone's or the
 * now-playing page's, sent as it finished on its own) - the next film or song
 * would take them. The first other command goes back where it was. */
void drop_stale_stops()
{
    remote::Command c;
    while (remote::take(&c))
        if (c.kind != remote::Command::Stop) {
            remote::put_back(c);
            break;
        }
}

void stop_theme()
{
    s_theme_for.clear();
    if (s_theme_stop)
        *s_theme_stop = true;   /* what plays next waits for it on s_player_lock */
}

/* Each frame: the theme the open page wants, started or stopped to match. */
void theme_follow()
{
    std::string want;
    /* (None in a SyncPlay group: what plays is the group's.) */
    if (!s_stack.empty() && !s_music_on && settings::get().local.theme_music && !syncplay::active())
        if (const auto *d = dynamic_cast<const ui::Detail *>(s_stack.back().get())) {
            const std::string &t = d->item().type;
            if (t == "Movie" || t == "Series" || t == "Season" || t == "Episode")
                want = d->item().id;
        }
    if (want == s_theme_for)
        return;
    stop_theme();
    s_theme_for = want;
    if (want.empty())
        return;
    auto stop = std::make_shared<std::atomic<bool>>(false);
    s_theme_stop = stop;
    jf::Client *c = s_client;
    jelly5::spawn([c, want, stop] {
        usleep(600 * 1000);   /* a page only passed through starts nothing */
        if (*stop)
            return;
        const std::vector<jf::Item> songs = c->theme_songs(want);
        if (songs.empty() || *stop || s_music_on)
            return;
        /* The last playback (a theme winding down, a film) out of the player first. */
        std::lock_guard<std::mutex> g(s_player_lock);
        if (*stop || s_music_on)
            return;
        s_theme_on = true;
        nuvio_player_set_headless(1);
        nuvio_player_set_stop(stop.get());   /* a stop from here on ends this theme, wherever it is */
        jelly5_play_theme(*c, songs.front());
        nuvio_player_set_stop(nullptr);
        nuvio_player_set_headless(0);
        drop_stale_stops();   /* a phone's Stop meant for this theme must not reach the next player */
        s_theme_on = false;
    });   /* no thread: no theme */
}

void stop_music(bool wait = true)
{
    if (s_music_stop)
        *s_music_stop = true;
    if (!s_music_on || !wait)
        return;
    for (int i = 0; i < 300 && s_music_on; i++)
        usleep(10 * 1000);
    if (s_music_on)
        evo_bt("jelly5: music did not stop in 3 s");
}

void open_now_playing()
{
    if (s_now_page && !s_stack.empty() && s_stack.back().get() == s_now_page)
        return;
    s_stack.emplace_back(new ui::NowPlaying());
    s_now_page = s_stack.back().get();
    s_now_page->activate();
}

/* Music plays on the player's thread without a picture; the menus stay up. */
void start_music(const jf::Item &item, bool shuffle, const std::vector<jf::Item> *queue, size_t start)
{
    stop_theme();   /* the new music's thread waits for the player, not this frame */
    stop_music(false);
    jf::Client *c = s_client;
    const std::vector<jf::Item> q = queue ? *queue : std::vector<jf::Item>();
    auto stop = std::make_shared<std::atomic<bool>>(false);
    s_music_stop = stop;
    s_music_on++;
    ui::forget_mini_player();
    if (s_now_page)   /* the page, if it is up, is kept for the new music (open_now_playing) */
        static_cast<ui::NowPlaying *>(s_now_page)->forget();
    const bool started = jelly5::spawn([c, item, shuffle, q, start, stop] {
        std::lock_guard<std::mutex> g(s_player_lock);   /* the last music or theme out of the player first */
        std::string error;
        bool ok = true;
        if (!*stop) {
            nuvio_player_set_headless(1);
            nuvio_player_set_stop(stop.get());
            ok = q.size() > 1 ? jelly5_play_queue(*c, q, start, &error) : jelly5_play(*c, item, &error, shuffle);
            nuvio_player_set_stop(nullptr);
            nuvio_player_set_headless(0);
        }
        if (!ok && !*stop)
            notify((T("Jelly5: kunne ikke spille av\n") + error).c_str());
        drop_stale_stops();   /* the page's Stop sent as the music ended must not reach the next player */
        s_music_on--;
    });
    if (!started) {   /* no thread: nothing plays */
        s_music_on--;
        return;
    }
    open_now_playing();
}

/* Fresh screens for a new account (nothing of the last one's library survives). */
void reset_screens()
{
    s_stack.clear();
    s_now_page = nullptr;
    s_home.reset(new ui::Home(*s_client));
    s_discover.reset(new ui::Home(*s_client, true));
    s_movies.reset(new ui::Library(*s_client, T("Filmer"), "Movie"));
    s_shows.reset(new ui::Library(*s_client, T("Serier"), "Series"));
    s_music.reset(new ui::Library(*s_client, T("Musikk"), "MusicAlbum"));
    livetv::attach(nullptr);   /* nothing of the last account's channels (use_account attaches the new one) */
    s_livetv.reset(new ui::LiveTv(*s_client));
    s_search.reset(new ui::Search(*s_client));
    s_settings.reset(new ui::SettingsScreen(*s_client));
    s_tab = s_nav_tab = ui::Nav::Home;
    s_nav_focus = false;
    std::lock_guard<std::mutex> g(s_state.lock);
    s_state.model = ui::HomeModel();
    s_state.views.clear();
    s_home_version = ~0u;
    s_state.discover = ui::HomeModel();
    s_state.discover_at = -1;
    s_state.discover_failed = false;
    s_state.discover_again = false;
    /* The last account's loads may still be running: they find the session moved
     * and drop what they bring; the new one need not wait for them. */
    s_state.discover_loading = false;
    s_state.discover_more_loading = false;
    s_state.discover_more_retry_at = 0;
    s_state.discover_appends.clear();
    s_state.latest_more_loading = false;
    s_state.latest_more_retry_at = 0;
    s_state.latest_appends.clear();
    s_discover_taken = ~0u;
}

/* An account signed out or removed from the console (already forgotten by
 * accounts): its token is ended on the server, best effort, and what was kept
 * for it here goes: its Seerr session and, unless another saved account is the
 * same user, its saved home screen and hero. own: the account's own client,
 * when it is being dropped anyway; else one is made just for this. */
void end_account(const accounts::Account &a, jf::Client *own = nullptr, bool leave_group = false)
{
    seerr_service::forget_account(a.server, a.user_id);
    bool shared = false;
    for (const accounts::Account &x : accounts::load())
        shared = shared || x.user_id == a.user_id;
    jelly5::spawn([a, own, shared, leave_group] {
        std::unique_ptr<jf::Client> mine;
        jf::Client *c = own;
        if (!c && !a.token.empty()) {
            mine.reset(new jf::Client(a.server, s_device, "PlayStation 5"));
            mine->set_kind(jf::kind_of_key(a.kind));
            mine->set_session(a.token, a.user_id, a.user_name);
            c = mine.get();
        }
        /* The group's Leave first, on the same client: after the logout it would be refused. */
        if (leave_group && c && !c->post_json("/SyncPlay/Leave", "{}", nullptr))
            evo_bt("syncplay: leave failed: %s", c->last_error().c_str());
        if (c && !c->logout())
            evo_bt("jelly5: the server did not end the session: %s", c->last_error().c_str());
        if (!shared && !a.user_id.empty()) {
            /* (a load still running saves only for the current session, under this lock) */
            std::lock_guard<std::mutex> g(s_home_save_lock);
            std::remove(home_file(a.user_id).c_str());
            std::remove(hero_file(a.user_id).c_str());
            std::remove(livetv::history_file(a.user_id).c_str());
        }
    });
}

/* Opens the gate screen a worker asked for (main thread). */
void open_gate(const GateRequest &r)
{
    s_gate = r.kind;
    if (r.kind == Gate::Profiles) {
        if (!r.return_to || !s_profiles)
            s_profiles.reset(new ui::Profiles());
        s_profiles->activate();
    } else if (r.kind == Gate::Login) {
        /* The build's default server only before any account is saved: "+ Server" starts empty. */
        const std::string server = r.server.empty() && accounts::load().empty() ? std::string(JELLY5_SERVER) : r.server;
        s_login.reset(new ui::Login(*s_client, server, r.user, r.can_cancel, r.known_server));
        s_login->activate();
    }
}

void switch_to(const accounts::Account &a)
{
    stop_music();
    seerr_service::detach();
    syncplay::leave_async();   /* (never on this thread: the old server may be gone) */
    const unsigned session = ++s_session;
    jf::Client *c = client_for(a);
    s_client = c;
    s_conn_down = false;   /* (the last account's server, not this one's) */
    s_conn_back_at = -10;
    reset_screens();
    s_gate = Gate::None;
    set_phase(Phase::Connecting, T("Kobler til \xE2\x80\xA6"));
    if (!jelly5::spawn([c, session, a] { use_account(*c, session, a); })) {
        /* No thread: not left on "Kobler til", back to the profiles to pick again. */
        s_session++;
        open_gate({Gate::Profiles});
        set_phase(Phase::Gate);
    }
}

void gate_input(uint32_t p)
{
    if (s_gate == Gate::Profiles && s_profiles) {
        s_profiles->input(p);
        ui::Profiles::Choice ch;
        if (s_profiles->take_choice(&ch)) {
            if (ch.removed)
                end_account(ch.account);
            else if (ch.add)   /* another user on that server */
                open_gate({Gate::Login, ch.account.server, "", true, true});
            else if (ch.add_server)
                open_gate({Gate::Login, "", "", true});
            else
                switch_to(ch.account);
        }
    } else if (s_gate == Gate::Login && s_login) {
        const ui::Action a = s_login->input(p);
        if (a.kind == ui::Action::Back) {
            GateRequest r{accounts::load().empty() ? Gate::Login : Gate::Profiles, s_client->server(), "", false};
            r.return_to = true;
            open_gate(r);
        }
    }
}

/* Called every frame while a gate is up: a finished sign-in moves on. */
void gate_poll()
{
    accounts::Account a;
    if (s_gate == Gate::Login && s_login && s_login->take_result(&a)) {
        remember_account(a);
        switch_to(a);
        s_login.reset();   /* (and the password typed into it) */
    }
}

ui::Screen *screen_for(int tab)
{
    if (!s_stack.empty())
        return s_stack.back().get();
    switch (tab) {
    case ui::Nav::Movies: return s_movies.get();
    case ui::Nav::Shows: return s_shows.get();
    case ui::Nav::Music: return s_music.get();
    case ui::Nav::LiveTv: return s_livetv.get();
    case ui::Nav::Discover: return s_discover.get();
    case ui::Nav::Search: return s_search.get();
    case ui::Nav::Settings: return s_settings.get();
    default: return s_home.get();
    }
}

/* The library grids: the tabs' and those opened over them. */
template <typename F> void for_each_library(F f)
{
    for (ui::Library *lib : {s_movies.get(), s_shows.get(), s_music.get()})
        if (lib)
            f(lib);
    for (const auto &page : s_stack)
        if (auto *lib = dynamic_cast<ui::Library *>(page.get()))
            f(lib);
}

void open_tab(int tab)
{
    s_tab = tab;
    if (tab == ui::Nav::Settings) {
        std::lock_guard<std::mutex> g(s_state.lock);
        s_settings->set_server_info(s_state.server_name, s_state.server_version);
    }
    if (tab == ui::Nav::Discover)
        refresh_discover(300);   /* where titles stand moves: fresh after five minutes */
    screen_for(tab)->activate();
}

/* Finds what a phone's Play (or an Instant Mix: PlayInstantMix) asks for on a worker -
 * one request per item, each up to the client's timeout - and posts the queue for the
 * main loop (take_resolved). Meanwhile the phone's next commands wait in their queue. */
void resolve_play(const remote::Command &rc, bool remote)
{
    jf::Client *c = s_client;
    State::Resolved r;
    r.remote = remote;
    r.group = rc.play_command == "SyncPlay";
    r.session = s_session;
    r.plays = s_plays;
    s_resolving = r.session + 1;
    const bool started = jelly5::spawn([c, rc, r]() mutable {
        if (rc.item_ids.empty()) {
            /* nothing to find: an empty queue ("not found") */
        } else if (rc.play_command == "PlayInstantMix") {
            r.queue = c->instant_mix(rc.item_ids.front(), 60);
        } else {
            for (const std::string &id : rc.item_ids) {
                jf::Item it;
                if (c->item(id, &it))
                    r.queue.push_back(it);
            }
        }
        if (r.remote && !r.queue.empty()) {
            r.start = std::min((size_t)std::max(0, rc.start_index), r.queue.size() - 1);
            if (rc.play_command == "PlayShuffle") {
                for (size_t i = r.queue.size(); i > 1; i--)
                    std::swap(r.queue[i - 1], r.queue[jelly5_random_below(i)]);
                r.start = 0;
            }
            r.queue[r.start].position_ticks = rc.start_ticks;   /* the phone says where to start */
        }
        {
            std::lock_guard<std::mutex> g(s_state.lock);
            if (r.session == s_session) {   /* not over what a newer session found */
                s_state.resolved = std::move(r);
                s_state.resolved_set = true;
            }
        }
        unsigned mine = r.session + 1;
        s_resolving.compare_exchange_strong(mine, 0);   /* only its own session's mark */
    });
    if (!started) {
        evo_bt("jelly5: no thread to find what to play");
        s_resolving = 0;
    }
}

/* Top-level input once signed in: the tab bar, or the active screen. */
void shell_input(uint32_t p, jf::Item *play, bool *chose, bool *from_start, bool *shuffle)
{
    if ((p & NUVIO_BTN_TOUCHPAD) && s_music_on) {   /* the mini player: the now-playing page */
        s_nav_focus = false;
        open_now_playing();
        return;
    }
    if ((p & NUVIO_BTN_TRIANGLE) && s_stack.empty() && s_tab != ui::Nav::Search) {
        s_nav_focus = false;   /* △ from any tab: straight to search, as in YouTube on PS5 */
        s_nav_tab = ui::Nav::Search;
        open_tab(ui::Nav::Search);
        return;
    }
    /* L1/R1: the previous / next tab, as across the PS5's own menus. */
    if ((p & (NUVIO_BTN_L1 | NUVIO_BTN_R1)) && s_stack.empty() && !screen_for(s_tab)->modal()) {
        std::vector<int> order = s_nav.tabs();
        order.push_back(ui::Nav::Settings);
        const int at = (int)(std::find(order.begin(), order.end(), s_tab) - order.begin());
        const int to = at + ((p & NUVIO_BTN_R1) ? 1 : -1);
        if (at < (int)order.size() && to >= 0 && to < (int)order.size()) {
            s_nav_tab = order[to];
            open_tab(order[to]);
            if (!s_nav_focus)
                screen_for(order[to])->enter_from_top();
        } else {
            nuvio_input_pulse(70, 45);   /* the end: a soft bump */
        }
        return;
    }
    if (s_nav_focus && s_stack.empty()) {
        const int before = s_nav_tab;
        std::vector<int> order = s_nav.tabs();
        order.push_back(ui::Nav::Settings);   /* the avatar, last */
        const int at = (int)(std::find(order.begin(), order.end(), s_nav_tab) - order.begin());
        if ((p & NUVIO_BTN_LEFT) && at > 0 && at < (int)order.size())
            s_nav_tab = order[at - 1];
        else if ((p & NUVIO_BTN_RIGHT) && at + 1 < (int)order.size())
            s_nav_tab = order[at + 1];
        else if (p & (NUVIO_BTN_DOWN | NUVIO_BTN_CROSS)) {
            s_nav_focus = false;
            screen_for(s_tab)->enter_from_top();
        }
        else if ((p & NUVIO_BTN_CIRCLE) && s_tab != ui::Nav::Home)
            s_nav_tab = ui::Nav::Home;   /* back from any tab goes home, as on Netflix */
        if (s_nav_tab != before && s_nav_tab != s_tab)
            open_tab(s_nav_tab);         /* tvOS-style: focusing a tab opens it */
        return;
    }
    if (s_tab == ui::Nav::Discover && s_stack.empty() && s_discover->empty() && (p & NUVIO_BTN_CROSS)) {
        const seerr_service::Snapshot sn = seerr_service::snapshot();
        if (sn.state == seerr_service::State::Ready)
            refresh_discover(0, true);   /* the empty tab: ✕ asks Seerr again */
        else if (sn.state == seerr_service::State::SignedOut &&
                 (sn.why == seerr_service::Why::NeedPassword || sn.why == seerr_service::Why::WrongPassword))
            notify(T("Seerr: logg inn igjen under Innstillinger → Seerr"));   /* a password: only the viewer has it */
        else
            seerr_service::reconnect();  /* not signed in, or not answering: connect again (the rows follow) */
        return;
    }
    ui::Screen *in_screen = screen_for(s_tab);
    const ui::Action a = in_screen->input(p);
    if (in_screen->take_bump())
        nuvio_input_pulse(70, 45);   /* a soft bump at the edge */
    if (a.kind == ui::Action::Play || a.kind == ui::Action::PlayFromStart || a.kind == ui::Action::PlayShuffled) {
        nuvio_input_pulse(150, 70);  /* a firmer one to start */
        evo_bt("jelly5: play pressed");   /* (with the log's times: how long until the server answered) */
    }
    switch (a.kind) {
    case ui::Action::ToNav:
        if (s_stack.empty()) {
            s_nav_focus = true;
            s_nav_tab = s_tab;
        }
        break;
    case ui::Action::Play:
    case ui::Action::PlayFromStart:
    case ui::Action::PlayShuffled:
        *play = a.item;
        *chose = true;
        *from_start = a.kind == ui::Action::PlayFromStart;
        *shuffle = a.kind == ui::Action::PlayShuffled;
        s_queue = a.queue;
        s_queue_start = a.queue_start;
        break;
    case ui::Action::PlayMix: {   /* Jellyfin's Instant Mix from an album (or song, artist): found on a worker */
        if (resolving())
            break;   /* one is being found already */
        remote::Command mix;
        mix.play_command = "PlayInstantMix";
        mix.item_ids.push_back(a.item.id);
        resolve_play(mix, false);
        break;
    }
    case ui::Action::Open: {
        /* A Seerr title opens Seerr's page when the server does not have it, or
         * only some of it (the rest can be requested there); else the server's. */
        const bool seerr_page = a.item.external() && (a.item.ext.jellyfin_id.empty() ||
                                                      a.item.ext.status == (int)seerr::Status::PartiallyAvailable);
        ui::Screen::Card from;
        const bool have_from = screen_for(s_tab)->focused_card(&from);
        if (s_stack.size() >= 8) {   /* "more like this" chains stay bounded */
            ui::Screen *gone = s_stack.front().get();
            if (gone == s_now_page)   /* a freed page's address can come back: forget it */
                s_now_page = nullptr;
            if (gone == s_origin.page)
                s_origin.page = nullptr;
            s_stack.erase(s_stack.begin());
        }
        /* Seasons and episodes open their series' page. */
        jf::Item target = a.item;
        if (target.external() && !seerr_page) {   /* a Seerr title the server has: the server's own page */
            jf::Item own;
            own.id = target.ext.jellyfin_id;
            own.type = target.type;
            own.name = target.name;
            target = own;
        }
        if ((target.type == "Season" || target.type == "Episode") && !target.series_id.empty()) {
            target = jf::Item();
            target.id = a.item.series_id;
            target.type = "Series";
            target.name = a.item.series_name;
            /* An episode carries its series' backdrop and logo: shown at once. */
            target.backdrop_owner = a.item.backdrop_owner;
            target.backdrop_tag = a.item.backdrop_tag;
            target.backdrop_blurhash = a.item.backdrop_blurhash;
            target.logo_owner = a.item.logo_owner;
            target.logo_tag = a.item.logo_tag;
        }
        if (seerr_page)
            s_stack.emplace_back(new ui::SeerrDetail(*s_client, a.item));
        else if (target.type == "SyncPlay")
            s_stack.emplace_back(new ui::SyncPlayScreen(s_client->user_name()));
        else if (target.type == "Person")
            s_stack.emplace_back(new ui::Person(*s_client, target));
        else if (target.type == "MusicAlbum" || target.type == "Playlist")
            s_stack.emplace_back(new ui::Album(*s_client, target));
        else if (target.type == "MusicArtist")   /* an artist: their albums */
            s_stack.emplace_back(new ui::Library(*s_client, target.name, "MusicAlbum", "", true,
                                                 "&AlbumArtistIds=" + target.id));
        else if (target.type == "CollectionFolder" || target.type == "UserView")
            s_stack.emplace_back(new ui::Library(*s_client, target.name,
                                                 ui::Library::types_for(target.collection_type), target.id, true));
        else
            s_stack.emplace_back(new ui::Detail(*s_client, target));
        s_stack.back()->activate();
        s_origin.page = have_from ? s_stack.back().get() : nullptr;
        if (have_from)
            s_origin.card = from;
        break;
    }
    case ui::Action::Back:
        if (!s_stack.empty()) {
            if (s_stack.back().get() == s_now_page)
                s_now_page = nullptr;
            s_stack.pop_back();
            /* A grid watched from (via its title's page) shows what was watched. */
            ui::Screen *below = s_stack.empty() ? screen_for(s_tab) : s_stack.back().get();
            if (auto *lib = dynamic_cast<ui::Library *>(below))
                lib->refresh_if_stale();
        }
        break;
    case ui::Action::Changed: {   /* written, then Min liste, Fortsett å se and the rest follow */
        jf::Client *c = s_client;
        const unsigned session = s_session;
        const ui::UserDataChange ch = a.change;
        if (s_tab != ui::Nav::Home || !s_stack.empty())
            s_home->apply(ch);   /* the home rows were not the screen it was made on */
        for_each_library([&](ui::Library *lib) { lib->apply(ch); });   /* the grids, too */
        ui::Library::write_started();
        if (!jelly5::spawn([c, session, ch] {
            if (ch.favorite_set) c->set_favorite(ch.id, ch.favorite);
            if (ch.played_set) c->set_played(ch.id, ch.played);
            if (ch.resume_cleared) c->clear_position(ch.id);
            ui::Library::write_done();
            load_home(*c, session, true);
        }))
            ui::Library::write_done();   /* no thread: nothing written, no refresh waits for it */
        break;
    }
    case ui::Action::SwitchUser:
        stop_music();
        seerr_service::detach();
        syncplay::leave_async();
        s_session++;
        open_gate({Gate::Profiles});
        set_phase(Phase::Gate);
        break;
    case ui::Action::SignOut: {
        stop_music();
        seerr_service::detach();
        const bool in_group = syncplay::forget_here();   /* told by end_account, before its logout */
        accounts::forget(s_client->server(), s_client->user_id());
        accounts::Account gone;
        gone.server = s_client->server();
        gone.user_id = s_client->user_id();
        gone.token = s_client->token();
        s_session++;   /* (first: a load still running no longer saves for it) */
        end_account(gone, s_client, in_group);   /* (that client is dropped here: never used again) */
        s_client = new_client(s_client->server());   /* signed out; screens are remade on the next sign-in */
        const bool others = !accounts::load().empty();
        open_gate({others ? Gate::Profiles : Gate::Login, s_client->server(), "", false});
        set_phase(Phase::Gate);
        break;
    }
    default:
        break;
    }
}

/* The tabs and their pills from the user's libraries (in the order they keep in
 * Jellyfin): Filmer, Serier and Musikk show when there is such a library; a tab
 * with several offers them as pills (Serier · Anime). Music: Album · Artister ·
 * Spillelister. True when the open tab went away: the caller then activates
 * Home, as a tab switch does (after s_state.lock, which the caller holds here). */
bool apply_views(const std::vector<jf::Item> &views)
{
    using Source = ui::Library::Source;
    std::vector<Source> movies, shows, music;
    std::string playlists;
    std::vector<const jf::Item *> music_libs;
    for (const jf::Item &v : views) {
        if (v.collection_type == "movies") movies.push_back({v.name, v.id, "Movie", ""});
        if (v.collection_type == "tvshows") shows.push_back({v.name, v.id, "Series", ""});
        if (v.collection_type == "music") music_libs.push_back(&v);
        if (v.collection_type == "playlists") playlists = v.id;
    }
    for (const jf::Item *v : music_libs)
        music.push_back({music_libs.size() > 1 ? v->name : std::string(T("Album")), v->id, "MusicAlbum", ""});
    if (!music_libs.empty()) {
        music.push_back({T("Artister"), music_libs.size() == 1 ? music_libs[0]->id : "", "MusicArtist", ""});
        if (!playlists.empty())
            music.push_back({T("Spillelister"), playlists, "Playlist", ""});
    }
    std::vector<int> tabs{ui::Nav::Home};
    if (!movies.empty()) { tabs.push_back(ui::Nav::Movies); s_movies->set_sources(movies); }
    if (!shows.empty()) { tabs.push_back(ui::Nav::Shows); s_shows->set_sources(shows); }
    if (!music.empty()) { tabs.push_back(ui::Nav::Music); s_music->set_sources(music); }
    if (livetv::available())
        tabs.push_back(ui::Nav::LiveTv);
    s_tabs_shown = {!movies.empty(), !shows.empty(), !music.empty()};
    if (seerr_service::available())
        tabs.push_back(ui::Nav::Discover);
    tabs.push_back(ui::Nav::Search);
    s_nav.set_tabs(tabs);
    /* A tab that went away (another account, a library removed): back home. */
    auto shown = [&](int t) { return t == ui::Nav::Settings || std::find(tabs.begin(), tabs.end(), t) != tabs.end(); };
    const bool gone = !shown(s_tab);
    if (gone)
        s_tab = ui::Nav::Home;
    if (!shown(s_nav_tab))
        s_nav_tab = s_tab;
    return gone;
}

/* ---- drawing (GPU, src/gfx) ------------------------------------------------------ */
/* The launch screen: starting up, a server that does not answer, nothing to show.
 * The backdrop the PS5 shows while it launches the app (the same picture), the
 * mark in the middle, and under it what is going on. busy: a thin line runs
 * under the mark. The line and the text come a second after start, so a quick
 * start shows only the mark. */
void draw_launch(double t, float a, const std::string &title, const std::string &line, bool busy,
                 const std::string &hint = "")
{
    if (a <= 0.f)
        return;
    static double first = -1;
    if (first < 0)
        first = t;
    const double age = t - first;
    gfx::push_opacity(a);
    if (const gfx::Texture *bg = ui::launch_backdrop())
        gfx::image({0, 0, gfx::W, gfx::H}, bg, 1.f, 0, true);
    else
        gfx::fill({0, 0, gfx::W, gfx::H}, 0xff07070cu);
    gfx::push_opacity(ui::smoothstep(std::min(1.f, (float)age / 0.6f)));   /* the mark fades in */
    ui::draw_brand(gfx::W / 2 - ui::brand_width(110) / 2, 560, 110);
    gfx::pop_opacity();
    gfx::push_opacity(ui::smoothstep(std::max(0.f, std::min(1.f, (float)(age - 1.0) / 0.5f))));
    float y = 650;
    if (busy) {   /* a short light sliding along a faint track, eased at both ends */
        const gfx::Rect track{gfx::W / 2 - 110, y, 220, 3};
        gfx::fill(track, 0x24ffffffu, 1.5f);
        const float p = ui::smoothstep((float)std::fmod(age, 1.6) / 1.6f), seg = 72;
        gfx::push_scissor(track);
        gfx::fill({track.x - seg + (track.w + seg) * p, y, seg, 3}, 0xd9ffffffu, 1.5f);
        gfx::pop_scissor();
        y += 60;
    } else {
        y += 10;
    }
    if (!title.empty())
        gfx::text(gfx::W / 2, y, title, {gfx::SemiBold, 30, 1400}, ui::kText, 1);
    if (!line.empty())
        gfx::text(gfx::W / 2, y + 46, line, {gfx::Medium, 24, 1400}, ui::kText2, 1);
    gfx::pop_opacity();
    if (!hint.empty())
        ui::draw_pad_hints(gfx::W / 2, 992, {{ui::PadButton::Circle, hint}}, 1);
    gfx::pop_opacity();
}

ui::Anim s_splash;                 /* 1 while starting, fades to 0 over the home screen */

/* Returns true when it drew something that will keep changing. */
bool draw_frame(double t, float dt)
{
    Phase phase;
    std::string message;
    int more_shelf = 0, more_page = 0, latest_start = 0;
    std::string latest_library, latest_type;
    bool more = false, more_latest = false, tab_gone = false;
    {
        std::lock_guard<std::mutex> g(s_state.lock);
        phase = s_state.phase;
        message = s_state.message;
        /* The tabs fill in behind the home screen: two seconds after it is up, each
         * one's first page and first posters, so opening a tab shows a full grid. */
        {   /* (after the fresh rows, not the saved ones: it must not slow those down) */
            static bool s_fresh_seen = false;
            static double s_home_since = 0;
            if (phase != Phase::Home || !s_home_fresh)
                s_fresh_seen = false;
            else if (!s_fresh_seen)
                s_fresh_seen = true, s_home_since = now_s();
            else if (now_s() - s_home_since > 2.0 && s_stack.empty())
                for (int i = 0; i < 3; i++) {   /* the tabs the account has (none: nothing to load) */
                    ui::Library *lib = i == 0 ? s_movies.get() : i == 1 ? s_shows.get() : s_music.get();
                    if (lib && s_tabs_shown[i])
                        lib->preload();
                }
        }
        /* "Direkte nå": once a programme on it has ended, what airs is asked again (that
         * row only; checked twice a minute). */
        if (phase == Phase::Home) {
            static double s_live_checked = 0, s_live_fetched = 0;
            static std::atomic<bool> s_live_loading{false};
            /* (asked at most every 2 minutes: a channel whose listings end there stays "ended") */
            if (now_s() - s_live_checked > 30.0 && now_s() - s_live_fetched > 120.0 && !s_live_loading) {
                s_live_checked = now_s();
                bool stale = false;
                const int64_t t = livetv::now();
                for (const ui::HomeRow &r : s_state.model.rows)
                    if (r.kind == ui::HomeRow::LiveNow)
                        for (const jf::Item &ch : r.items) {
                            const jf::Item *p = ch.now_on();   /* (nothing listed: maybe there is now) */
                            stale = stale || !p || p->end_utc <= t;
                        }
                if (stale) {
                    s_live_loading = true;
                    s_live_fetched = now_s();
                    jf::Client *c = s_client;
                    const unsigned session = s_session;
                    if (!jelly5::spawn([c, session] {
                            std::vector<jf::Item> live = c->channels(0, 24, true).items;
                            std::lock_guard<std::mutex> g(s_state.lock);
                            s_live_loading = false;
                            if (session != s_session || live.empty())
                                return;
                            for (ui::HomeRow &r : s_state.model.rows)
                                if (r.kind == ui::HomeRow::LiveNow)
                                    r.items = std::move(live);
                            s_model_version++;
                        }))
                        s_live_loading = false;
                }
            }
        }
        if (phase == Phase::Home && s_model_version != s_home_version) {
            s_home_version = s_model_version;
            s_home->set_model(s_state.model);
            s_state.latest_appends.clear();   /* the whole model has them already */
            tab_gone = apply_views(s_state.views);
            const std::string &tag = s_client->user_image_tag();
            s_nav.set_user(s_client->user_name(),
                           tag.empty() ? "" : s_client->server() + "/Users/" + s_client->user_id() +
                                                  "/Images/Primary?tag=" + tag + "&fillWidth=440");
        }
        if (s_discover_version != s_discover_taken) {
            s_discover_taken = s_discover_version;
            s_discover->set_model(s_state.discover);
            s_state.discover_appends.clear();   /* the whole model has them already */
        } else if (!s_state.discover_appends.empty()) {
            for (const auto &ap : s_state.discover_appends)
                s_discover->append(ap.shelf, ap.page, ap.more, ap.items);
            s_state.discover_appends.clear();
        }
        if (!s_state.latest_appends.empty()) {
            for (const auto &ap : s_state.latest_appends)
                if (s_home)
                    s_home->append_latest(ap.library, ap.start, ap.more, ap.items);
            s_state.latest_appends.clear();
        }
        more = s_tab == ui::Nav::Discover && s_stack.empty() && s_discover->wants_more(&more_shelf, &more_page);
        more_latest = s_home && phase == Phase::Home && s_tab == ui::Nav::Home && s_stack.empty() &&
                      s_home->wants_more_latest(&latest_library, &latest_type, &latest_start);
    }
    if (tab_gone)
        s_home->activate();
    /* A request or a withdrawal here: "Mine forespørsler" and the rows read Seerr again. */
    static unsigned seen_seerr_changes = 0;
    if (seerr_service::changes() != seen_seerr_changes) {
        seen_seerr_changes = seerr_service::changes();
        refresh_mine(s_session);
    }
    /* Near the end of one of Seerr's rows: its next page. Outside the lock, which
     * load_more_discover takes itself (taking it twice aborted the app). */
    if (more)
        load_more_discover(s_session, more_shelf, more_page);
    if (more_latest)
        load_more_latest(s_session, latest_library, latest_type, latest_start);
    art::tick();
    gfx::begin_frame();
    /* PS VR2: the menus are a room, not a picture on a screen: everything
     * this frame draws goes into it as objects (the canvas stays clear). */
    {   /* PS VR2: a new screen (a page opened or closed, another tab) glides into the room */
        static const void *last_top = nullptr;
        static int last_tab = -1, last_phase = -1;
        const void *top = s_stack.empty() ? nullptr : (const void *)s_stack.back().get();
        if (top != last_top || (int)s_tab != last_tab || (int)phase != last_phase) {
            if (last_phase >= 0)
                gfx::vr_scene_enter();
            last_top = top, last_tab = (int)s_tab, last_phase = (int)phase;
        }
    }
    const bool vr_room = gfx::vr_scene_begin();
    if (vr_room)
        gfx::vr_world();
    bool animating = true;
    if (s_saver.on() && phase == Phase::Home) {
        s_saver.draw(t);
        if (vr_room)
            gfx::vr_scene_end();
        gfx::end_frame();
        return true;
    }
    static double s_since = 0;   /* when the phase on screen began */
    static Phase s_was = Phase::Gate;
    if (phase != s_was)
        s_was = phase, s_since = t;
    switch (phase) {
    case Phase::Connecting:
    case Phase::Loading: {
        /* Connecting longer than a moment: the way out is shown (○ works from the start). */
        s_splash.snap(1.f);
        const bool slow = phase == Phase::Connecting && t - s_since > 2.0;
        draw_launch(t, 1.f, message, "", true, slow ? T("Bytt bruker eller server") : "");
        if (phase == Phase::Connecting && !slow)
            animating = true;   /* (until the hint is up) */
        break;
    }
    case Phase::Failed:
        draw_launch(t, 1.f, message, "", true, T("Bytt bruker eller server"));   /* (it tries again) */
        break;
    case Phase::Gate:
        s_splash.snap(0.f);
        if (s_gate == Gate::Profiles && s_profiles) {
            s_profiles->draw(t, dt);
            animating = s_profiles->animating();
        } else if (s_gate == Gate::Login && s_login) {
            s_login->draw(t, dt);
        }
        break;
    case Phase::Home:
        if (s_tab == ui::Nav::Home && s_stack.empty() && s_home->empty()) {
            draw_launch(t, 1.f, T("Ingenting å vise ennå"), T("Legg til filmer eller serier på serveren din."), false);
            /* The bar stays: Musikk, Søk and Innstillinger are still there (↑ or ○ reach it). */
            s_nav.draw(1.f, s_tab, s_nav_focus ? s_nav_tab : -1, dt, &animating);
            if (s_music_on) {
                ui::draw_mini_player(t, 1.f);
                animating = true;
            }
            if (draw_connection(t))
                animating = true;
            theme_follow();
        } else {
            ui::Screen *scr = screen_for(s_tab);
            const float enter = scr->enter();
            if (enter < 1.f) {
                /* A page fading in: the screen below stays under it until it is opaque. */
                ui::Screen *below = s_stack.size() >= 2 ? s_stack[s_stack.size() - 2].get()
                                                        : (s_tab == ui::Nav::Movies   ? (ui::Screen *)s_movies.get()
                                                           : s_tab == ui::Nav::Shows  ? (ui::Screen *)s_shows.get()
                                                           : s_tab == ui::Nav::Music  ? (ui::Screen *)s_music.get()
                                                           : s_tab == ui::Nav::LiveTv ? (ui::Screen *)s_livetv.get()
                                                           : s_tab == ui::Nav::Discover ? (ui::Screen *)s_discover.get()
                                                           : s_tab == ui::Nav::Search ? (ui::Screen *)s_search.get()
                                                                                      : (ui::Screen *)s_home.get());
                below->draw(t, dt);
                /* The card it was opened from lifts a little toward the viewer and fades as
                 * the page comes in: a hint of where the page came from, easy on the eye. */
                if (s_origin.page == scr) {
                    const ui::Screen::Card &c = s_origin.card;
                    const float e = ui::smoothstep(std::min(1.f, enter * 1.4f));
                    const float k = 1.f + 0.12f * e;
                    const gfx::Rect r{c.rect.x - c.rect.w * (k - 1) / 2, c.rect.y - c.rect.h * (k - 1) / 2, c.rect.w * k,
                                      c.rect.h * k};
                    const float fade = 1.f - e;
                    if (const gfx::Texture *tex = art::get(c.url, 640, 720))
                        gfx::image(r, tex, fade, c.radius * k, true);
                    else if (const gfx::Texture *bh = art::blurhash(c.blurhash))
                        gfx::image(r, bh, fade, c.radius * k, true);
                }
                gfx::push_opacity(enter);
            }
            scr->set_focused(!s_nav_focus || !s_stack.empty());
            scr->draw(t, dt);
            bool discover_wait = false;
            if (s_tab == ui::Nav::Discover && s_stack.empty() && s_discover->empty()) {
                /* Seerr's tab before its rows have come (or when they could not). */
                bool failed;
                {
                    std::lock_guard<std::mutex> g(s_state.lock);
                    failed = s_state.discover_failed && !s_state.discover_loading;
                }
                /* Seerr answered with nothing, or did not answer: either way ✕ asks again. */
                const seerr_service::State st = seerr_service::snapshot().state;
                const bool ready = st == seerr_service::State::Ready;
                const bool fetching = st == seerr_service::State::Connecting || (ready && !failed);
                const std::string text = fetching ? T("Henter \xE2\x80\xA6")
                                         : ready ? T("Ingenting å vise akkurat nå \xE2\x80\x93 \xE2\x9C\x95 for å prøve igjen")
                                         : st == seerr_service::State::SignedOut
                                             ? T("Ikke pålogget Seerr \xE2\x80\x93 \xE2\x9C\x95 for å logge på igjen")
                                             : T("Seerr svarer ikke \xE2\x80\x93 \xE2\x9C\x95 for å prøve igjen");
                gfx::text(gfx::W / 2, gfx::H / 2, text, {gfx::SemiBold, 34}, fetching ? ui::kText3 : ui::kText2, 1);
                discover_wait = fetching;
            }
            if (enter < 1.f)
                gfx::pop_opacity();
            animating = scr->animating() || discover_wait;   /* "Henter …" until the rows come */
            const float nav = !s_stack.empty() ? 0.f : s_nav_focus ? 1.f : scr->nav_alpha();
            s_nav.draw(nav, s_tab, s_nav_focus ? s_nav_tab : -1, dt, &animating);
            /* The music page closes when the music ends; elsewhere the mini player shows it. */
            if (s_now_page && !s_music_on && !s_stack.empty() && s_stack.back().get() == s_now_page) {
                s_stack.pop_back();
                s_now_page = nullptr;
            }
            if (s_music_on && (s_stack.empty() || s_stack.back().get() != s_now_page)) {
                ui::draw_mini_player(t, 1.f);
                animating = true;
            }
            if (draw_connection(t))
                animating = true;
            theme_follow();
        }
        /* The splash fades away over the first frames of the home screen. */
        s_splash.to(0.f);
        if (s_splash.step(dt, 6.f))
            animating = true;
        draw_launch(t, s_splash.value, "", "", true);   /* (the line fades with it) */
        break;
    }
    if (ui::marquee_take_animating())
        animating = true;   /* a focused title is gliding to show its end */
    if (vr_room)
        gfx::vr_scene_end();
    gfx::end_frame();
    startup_mark("first frame");
    /* The first screen complete: home up, the splash gone, no picture still on its way. */
    if (phase == Phase::Home && s_splash.value <= 0.f && !art::animating())
        startup_mark("home complete");
    return animating;
}

/* The server out of reach: s_client's requests get no answer at all (unreachable_streak).
 * A note at the top says so while the app asks the server every 4 s; when it
 * answers, the note says so briefly and the home rows reload. Returns true while
 * it shows (frames are wanted). */
bool draw_connection(double now)
{
    static bool s_pinging = false;
    static double s_last_ping = 0;
    static std::mutex s_ping_lock;
    const bool down = s_client->unreachable_streak() >= 2;
    if (down) {
        s_conn_down = true;
        std::lock_guard<std::mutex> g(s_ping_lock);
        if (!s_pinging && now - s_last_ping > 4.0) {
            s_pinging = true;
            s_last_ping = now;
            jf::Client *c = s_client;
            if (!jelly5::spawn([c] {
                    c->ping();
                    std::lock_guard<std::mutex> g2(s_ping_lock);
                    s_pinging = false;
                }))
                s_pinging = false;   /* no thread: pinged again in 4 s */
        }
    } else if (s_conn_down) {
        s_conn_down = false;
        s_conn_back_at = now;
        jf::Client *c = s_client;
        const unsigned session = s_session;
        jelly5::spawn([c, session] { load_home(*c, session, true); });
    }
    const bool back = now - s_conn_back_at < 2.5;
    if (!s_conn_down && !back)
        return false;
    const std::string text = s_conn_down ? T("Ingen kontakt med serveren \xE2\x80\x93 pr\xC3\xB8ver igjen \xE2\x80\xA6")
                                         : T("Tilkoblet igjen");
    const gfx::TextStyle ts{gfx::SemiBold, 24};
    const float w = gfx::text_width(text, ts) + 72;
    const gfx::Rect r{gfx::W / 2 - w / 2, 136, w, 60};
    ui::glass_panel(r, 30, 1.f, true);
    gfx::fill({r.x + 26, r.y + 25, 10, 10}, s_conn_down ? 0xffff9f0au : 0xff30d158u, 5);   /* amber: away, green: back */
    gfx::text(r.x + 48, r.y + 39, text, ts, ui::kText);
    return true;
}

/* What a chosen item plays: a series starts at its next episode. */
bool resolve_playable(jf::Item *item)
{
    if (item->type == "TvChannel")
        return true;
    if (item->type == "Program") {   /* what airs: its channel (a recording plays as itself) */
        if (item->channel_id.empty())
            return false;
        jf::Item ch;
        const livetv::GuideRef g = livetv::guide();   /* (held: a refresh may replace it meanwhile) */
        if (const jf::Item *known = g->channel(item->channel_id)) {
            ch = *known;
        } else {
            ch.id = item->channel_id;
            ch.name = item->channel_name;
            ch.type = "TvChannel";
            ch.primary_tag = item->channel_primary_tag;
        }
        *item = ch;
        return true;
    }
    if (item->type == "Movie" || item->type == "Episode" || item->type == "Video" || item->type == "Trailer" ||
        item->type == "Recording" ||   /* (a DVR recording, as older servers name it) */
        item->type == "MusicVideo" || item->type == "Audio")
        return true;
    if (item->type == "MusicAlbum") {   /* from Min liste or search: its first track */
        for (const jf::Item &t : s_client->children(item->id, "ParentIndexNumber,IndexNumber,SortName", 1))
            if (t.type == "Audio") {
                *item = t;
                return true;
            }
        return false;
    }
    if (item->type == "Season") {
        /* A season (the "recently added" rows group episodes by season):
         * its first unwatched episode, else its first. */
        const std::vector<jf::Item> eps = s_client->episodes(item->series_id, item->id);
        for (const jf::Item &e : eps)
            if (!e.played) {
                *item = e;
                return true;
            }
        if (eps.empty())
            return false;
        *item = eps.front();
        return true;
    }
    if (item->type != "Series")
        return false;
    /* As the detail page's Play: a started episode, else the next one (NextUp
     * leaves out a started one), else the first outside the specials. */
    std::vector<jf::Item> resume, next;
    jelly5::run_all({[&] { resume = s_client->resume(1, item->id); },
                     [&] { next = s_client->next_up(1, item->id); }});
    if (!resume.empty()) {
        *item = resume.front();
        return true;
    }
    if (!next.empty()) {
        *item = next.front();
        return true;
    }
    const std::vector<jf::Item> eps = s_client->episodes(item->id, std::string());
    if (eps.empty()) {
        evo_bt("jelly5: nothing to play in %s: %s", item->name.c_str(), s_client->last_error().c_str());
        return false;
    }
    for (const jf::Item &e : eps)
        if (e.parent_index > 0) {
            *item = e;
            return true;
        }
    *item = eps.front();   /* only specials */
    return true;
}

/* A film chosen while the music or a theme still had the player (main thread). */
struct FilmWaiting {
    jf::Item item;
    bool shuffle;
    std::vector<jf::Item> queue;
    size_t start;
};
std::unique_ptr<FilmWaiting> s_film;
bool start_film();

void play(jf::Item item, bool from_start, bool shuffle = false, const std::vector<jf::Item> *queue = nullptr,
          size_t start = 0)
{
    s_plays++;   /* a queue still being found for an earlier play is dropped */
    stop_theme();   /* the page's theme song makes way (the film waits for it below) */
    if (queue && !queue->empty())
        item = (*queue)[std::min(start, queue->size() - 1)];
    if (shuffle && item.type == "Episode")
        from_start = true;   /* Tilfeldig: each episode from its start, so no resume point to ask for */
    item.from_start = from_start;
    if (from_start) {
        item.position_ticks = 0;
    } else if (item.type == "Movie" || item.type == "Episode") {
        /* Where the server has it now: a card can be older than that (the saved home
         * screen, a page left open, another device watched on), and playing from its
         * position would also report that old position back. */
        jf::Item fresh;
        if (s_client->item(item.id, &fresh))
            item.position_ticks = fresh.position_ticks;
    }
    /* Side-by-side and top-and-bottom 3D: the PS5 has no 3D output, and the two
     * squeezed pictures are no way to watch. MVC (3D Blu-ray) plays its 2D view. */
    jelly5_vr_set_stereo(jelly5_vr_stereo_of(item.video3d.c_str()));   /* each eye its half, in the headset */
    /* VR180 / 360 films say so in their name, as a marker of its own ("VR180",
     * "180°", "_180_", "180x180"); a film merely called "360" stays on a screen
     * (the player's VR format panel changes it). */
    evo_agc_vr_set_projection(jelly5_vr_projection_of(item.name.c_str()));
    evo_agc_vr_set_swap(0);   /* (the player's VR format panel changes all three) */
    if (!jelly5_vr_active() &&
        (item.video3d.find("SideBySide") != std::string::npos || item.video3d.find("TopAndBottom") != std::string::npos)) {
        notify(T("Jelly5: 3D-filer st\xC3\xB8ttes ikke p\xC3\xA5 PS5"));
        return;
    }
    if (!resolve_playable(&item)) {
        notify(T("Jelly5: fant ingenting å spille av her"));
        return;
    }
    if (from_start)
        item.position_ticks = 0;   /* (a series' started episode, too) */
    /* In a group: everyone plays it (not a TV channel: a group follows one timeline,
     * which live TV has not; it plays here only). */
    if (syncplay::active() && !s_group_play && item.type != "TvChannel") {
        syncplay::play(item);
        notify(T("Jelly5: startes for hele gruppen"));
        return;
    }
    s_group_play = false;
    if (item.type == "Audio") {   /* music: behind the menus */
        start_music(item, shuffle, queue, start);
        return;
    }
    stop_music(false);   /* a picture to show: the music ends first */
    /* Hand over to the player without a seam: this frame is the player's own
     * loading screen (its colour, the title's backdrop at 92 %, its gradient),
     * and the art it is about to ask for is already being fetched. */
    const std::string backdrop = s_client->image_url(item.backdrop_owner, "Backdrop", item.backdrop_tag, 1920);

    if (!backdrop.empty())
        ui_image_request(backdrop.c_str(), 1920, 1080, 0);
    if (item.type == "TvChannel") {   /* a channel: the tuning screen, as the player carries it on */
        ui::show_tuning(item.id, item.name);
        s_film.reset(new FilmWaiting{item, shuffle, queue ? *queue : std::vector<jf::Item>(), start});
        start_film();
        return;
    }
    gfx::begin_frame();
    const gfx::Rect full{0, 0, gfx::W, gfx::H};
    if (item.type == "Audio") {   /* the music screen's ground: its colour and the cover's hues */
        gfx::fill(full, ui::kBg);
        const std::string &hash = !item.album_blurhash.empty() ? item.album_blurhash : item.primary_blurhash;
        if (const gfx::Texture *bh = art::blurhash(hash))
            gfx::image(full, bh, 0.55f, 0, true);
        gfx::fill_hgradient(full, 0x8c07070au, 0xd907070au);
    } else if (gfx::vr_scene_begin()) {   /* PS VR2: the player's opening room, as it will draw it */
        gfx::vr_world();
        ui::vr_room_glow(item.backdrop_blurhash, 1.f);
        gfx::vr_depth(-3.5f);
        if (const gfx::Texture *t = art::get(backdrop, 1920, 1080))
            gfx::image({-480, -270, 2880, 1620}, t, 0.92f, 0, true);
        gfx::vr_scene_end();
    } else {
        gfx::fill(full, 0xff080b10u);
        if (const gfx::Texture *t = art::get(backdrop, 1920, 1080))
            gfx::image(full, t, 0.92f, 0, true);
        gfx::fill_vgradient({0, 0, gfx::W, 378}, 0x4d000000u, 0x99000000u);
        gfx::fill_vgradient({0, 378, gfx::W, 378}, 0x99000000u, 0xcc000000u);
        gfx::fill_vgradient({0, 756, gfx::W, 324}, 0xcc000000u, 0xe6000000u);
    }
    gfx::end_frame();

    s_film.reset(new FilmWaiting{item, shuffle, queue ? *queue : std::vector<jf::Item>(), start});
    start_film();
}

/* The film play() handed over, once the music or theme stopped there is out of the
 * player (their stop lands when an open in progress finishes). Until then the main
 * loop calls this each pass with the loading frame up, and no frame waits on it. */
bool start_film()
{
    if (!s_film || !s_player_lock.try_lock())
        return false;
    std::lock_guard<std::mutex> g(s_player_lock, std::adopt_lock);
    const FilmWaiting w = std::move(*s_film);
    s_film.reset();
    nuvio_input_close();
    nuvio_player_set_headless(0);
    std::string error;
    const bool ok = w.queue.size() > 1 ? jelly5_play_queue(*s_client, w.queue, w.start, &error)
                                       : jelly5_play(*s_client, w.item, &error, w.shuffle);
    if (!ok)
        notify((T("Jelly5: kunne ikke spille av\n") + error).c_str());
    nuvio_input_open(s_user);
    /* Back at once; positions and "next up" refresh behind the screen. */
    for_each_library([](ui::Library *lib) { lib->mark_stale(); });   /* played marks: when next shown */
    if (!s_stack.empty())
        s_stack.back()->activate();   /* a detail page reloads its progress */
    jf::Client *c = s_client;
    const unsigned session = s_session;
    jelly5::spawn([c, session] {
        jelly5_wait_reports(4000);   /* the position just reported, before reading it back */
        load_home(*c, session, true);
        load_extras(*c, session);   /* what was just watched shapes "Fordi du så" */
    });
    return true;
}

/* A command from a phone while the menus are up: play what it sent, or show
 * its message. (During playback the player takes them itself.) "Play next" and
 * "Add to queue" with nothing playing play it now, as the web client does. */
void remote_idle(const remote::Command &rc)
{
    if (rc.kind == remote::Command::Message) {
        notify((rc.header.empty() ? rc.text : rc.header + "\n" + rc.text).c_str());
        return;
    }
    if (rc.kind == remote::Command::Play)
        resolve_play(rc, true);   /* played by play_resolved once found */
}

/* The queue resolve_play found, if it is still wanted. */
bool take_resolved(State::Resolved *out)
{
    std::lock_guard<std::mutex> g(s_state.lock);
    if (!s_state.resolved_set)
        return false;
    s_state.resolved_set = false;
    *out = std::move(s_state.resolved);
    return out->session == s_session && out->plays == s_plays;
}

void play_resolved(State::Resolved &r)
{
    if (r.queue.empty()) {
        notify(r.remote ? T("Jelly5: fant ikke det som ble sendt") : T("Jelly5: serveren fant ingen miks her"));
        return;
    }
    if (r.remote) {
        evo_bt("jelly5: remote play %s (%zu in queue)", r.queue[r.start].name.c_str(), r.queue.size());
        s_group_play = r.group;
        s_stack.clear();   /* back from playback on the home screen */
        s_tab = s_nav_tab = ui::Nav::Home;
        s_nav_focus = false;
    }
    play(r.queue[r.start], false, false, &r.queue, r.start);
}

} // namespace

/* PS VR2: a failed start's reason for the viewer (the details are in the log). */
static std::string vr_reason_text(const char *why)
{
    const char *code = nullptr;
    switch (jelly5_vr_reason_kind(why, &code)) {
    case 1: return T("Ingen PS VR2 er koblet til");
    case 2: return T("Ikke nok minne");
    default: return T("Hodesettet svarte ikke") + (code ? " (" + std::string(code, strnlen(code, 10)) + ")" : std::string());
    }
}

#ifdef JELLY5_LOG_HOST
/* What is on screen, for the log's frame timing (development builds). */
static const char *screen_label()
{
    if (!s_stack.empty()) {
        ui::Screen *s = s_stack.back().get();
        if (dynamic_cast<ui::SeerrDetail *>(s))
            return s->modal() ? "Seerr page (sheet)" : "Seerr page";
        if (dynamic_cast<ui::Detail *>(s))
            return s->modal() ? "detail page (sheet)" : "detail page";
        return "a page";
    }
    switch (s_tab) {
    case ui::Nav::Movies: case ui::Nav::Shows: case ui::Nav::Music: return "a library";
    case ui::Nav::LiveTv: return s_livetv && s_livetv->modal() ? "live tv (sheet)" : "live tv";
    case ui::Nav::Search: return "search";
    case ui::Nav::Settings: return "settings";
    default: return "home";
    }
}
#endif

/* Imports the console left NULL (see scripts/build.sh). */
extern "C" __attribute__((weak)) int nuvio_import_count(void) { return 0; }
extern "C" __attribute__((weak)) const char *nuvio_import_null(int) { return nullptr; }

int main()
{
    install_crash_handler();
    evo_bt("jelly5: app start " JELLY5_VERSION);
    startup_mark("main");
    for (int i = 0; i < nuvio_import_count(); i++)
        if (const char *name = nuvio_import_null(i))
            evo_bt("jelly5: import %s is NULL on this console", name);

    if (init_hardware() != 0) {
        notify(T("Jelly5: skjermen kunne ikke startes"));
        for (;;)
            usleep(1000 * 1000);
    }
    if (ui_text_init() != 0 || !gfx::init())
        evo_bt("jelly5: ui init failed");
    art::set_placeholder(ui::draw_glass_placeholder);   /* posters without a BlurHash (Emby, Seerr): glass */
    nuvio_input_open(s_user);

    char device[48];
    std::snprintf(device, sizeof device, "jelly5-ps5-%d", s_user);
    s_device = device;
    settings::load_local();
    accounts::set_ps5_user(s_user);   /* each PS5 user keeps their own Jellyfin account */
    i18n::set_choice(settings::get().local.language);
    evo_agc_vr_set_ambilight(settings::get().local.vr_ambilight ? 1 : 0);
    evo_agc_vr_set_softness(settings::get().local.vr_softness);
    {
        static const float k_film_deg[4] = {48.f, 64.f, 80.f, 96.f};
        evo_agc_vr_set_film_size(k_film_deg[settings::get().local.vr_film_size & 3]);
        evo_agc_vr_set_curved(settings::get().local.vr_curved ? 1 : 0);
    }
    /* 120 Hz where the display has it: smoother menus, and 24p film without 3:2 judder. */
    if (settings::get().local.refresh_120 && evo_agc_runtime_supports_120hz())
        evo_agc_runtime_set_120hz(1);
    s_boot_has_account = accounts::last(&s_boot_account);
    s_client = s_boot_client = s_boot_has_account ? client_for(s_boot_account) : new_client(JELLY5_SERVER);
    reset_screens();

    pthread_t w;
    pthread_create(&w, nullptr, boot, nullptr);
    pthread_detach(w);

    /* No self-exit: exit() teardown faults in an app process (SIGSYS, seen on
     * hardware and in EVO). The app is closed with the PS button. */
    const double t0 = now_s();
    double last = t0;
    bool animating = true;
    Phase last_phase = Phase::Connecting;
    unsigned last_model = ~0u, last_discover = ~0u, last_appended = 0;
    time_t last_minute = time(nullptr) / 60;   /* the top bar's clock: a frame when the minute turns */
    int idle_frames = 0;
    unsigned frames = 0;
    unsigned lang_gen = i18n::generation();
    unsigned seerr_gen = seerr_service::generation();
    unsigned seerr_images = seerr_service::images_generation();
    [[maybe_unused]] bool waited = true;   /* the loop chose to wait since the last frame (nothing moved; read by
                                            * the development builds' frame timing) */
    constexpr double kOptionsHoldSeconds = 0.6;
    ui::Library *options_library = nullptr;
    double options_started = 0.0;
    for (;;) {
        nuvio_input_state in;
        nuvio_input_poll(&in);
        ime::poll();
        if (ime::active())
            in.pressed = 0;   /* the system keyboard has the controller */
        if (s_film) {   /* a film waits, its loading frame up, for the player to be free */
            options_library = nullptr;
            if (in.pressed & NUVIO_BTN_CIRCLE) {
                s_film.reset();   /* not after all: back to the page */
                in.pressed = 0;
                animating = true;
            } else {
                if (!start_film())
                    usleep(8000);
                last = now_s();
                waited = true;
                continue;
            }
        }

        Phase phase;
        GateRequest gate;
        {
            std::lock_guard<std::mutex> g(s_state.lock);
            phase = s_state.phase;
            if (s_state.gate.kind != Gate::None) {
                gate = s_state.gate;
                s_state.gate = GateRequest();
            }
        }
        if (gate.kind != Gate::None)
            open_gate(gate);
        accounts::Account follow;
        bool follow_set = false;
        {
            std::lock_guard<std::mutex> g(s_state.lock);
            if (s_state.follow_set) {
                follow = s_state.follow;
                follow_set = s_state.follow_session == s_session;
                s_state.follow_set = false;
            }
        }
        if (follow_set)
            switch_to(follow);   /* the server at its new address (only for the sign-in still on screen) */

        /* The screensaver: on after a while without a button; any button wakes the
         * app and is only that. */
        static double last_input = now_s();
        if (in.pressed) {
            last_input = now_s();
            if (s_saver.on()) {
                s_saver.stop();
                in.pressed = 0;
                animating = true;
            }
        } else if (!s_saver.on() && phase == Phase::Home && !ime::active() && now_s() - last_input > kSaverAfter) {
            s_saver.start(saver_slides(), now_s() - t0);
            animating = true;
        }

        /* In a library, defer Options until release so a hold can open the
         * sort sheet without first opening the selected title's menu. */
        const bool start_options = in.pressed == NUVIO_BTN_OPTIONS && (in.held & NUVIO_BTN_OPTIONS);
        ui::Library *library = nullptr;
        if ((options_library || start_options) && phase == Phase::Home && s_home_version == s_model_version &&
            (!s_nav_focus || !s_stack.empty()) && !s_saver.on() && !ime::active()) {
            library = dynamic_cast<ui::Library *>(screen_for(s_tab));
            if (library && library->modal())
                library = nullptr;
        }
        if (library != options_library || (in.pressed & ~NUVIO_BTN_OPTIONS))
            options_library = nullptr;
        if (library && start_options) {
            if (!options_library) {
                options_library = library;
                options_started = now_s();
            }
            in.pressed &= ~NUVIO_BTN_OPTIONS;
        }
        if (options_library) {
            if (now_s() - options_started >= kOptionsHoldSeconds) {
                in.pressed |= NUVIO_BTN_SQUARE;
                options_library = nullptr;
            } else if (in.released & NUVIO_BTN_OPTIONS) {
                in.pressed |= NUVIO_BTN_OPTIONS;
                options_library = nullptr;
            }
        }

        jf::Item chosen;
        bool chose = false, from_start = false, shuffle = false;
        if (in.pressed) {
            if (phase == Phase::Gate)
                gate_input(in.pressed);
            else if ((phase == Phase::Failed || phase == Phase::Connecting) && (in.pressed & NUVIO_BTN_CIRCLE)) {
                s_session++;
                open_gate({accounts::load().empty() ? Gate::Login : Gate::Profiles, s_client->server(), "", false});
                set_phase(Phase::Gate);
            } else if (phase == Phase::Home && s_home_version == s_model_version)
                shell_input(in.pressed, &chosen, &chose, &from_start, &shuffle);
        }
        if (phase == Phase::Gate)
            gate_poll();
        if (lang_gen != i18n::generation()) {   /* Innstillinger -> Språk: rebuild the text that was built */
            lang_gen = i18n::generation();
            s_movies->set_title(T("Filmer"));
            s_shows->set_title(T("Serier"));
            s_music->set_title(T("Musikk"));
            bool tab_gone;
            {
                std::lock_guard<std::mutex> g(s_state.lock);
                tab_gone = apply_views(s_state.views);   /* the pills' labels */
            }
            if (tab_gone)
                s_home->activate();
            if (phase == Phase::Home) {
                jf::Client *c = s_client;
                const unsigned session = s_session;
                jelly5::spawn([c, session] {
                    load_home(*c, session, true);
                    load_extras(*c, session);
                });
                seerr_service::set_language();   /* Seerr's titles and rows in the new language */
                refresh_discover(0, true);
            }
        }
        State::Resolved resolved;   /* a phone's Play or an Instant Mix, found */
        if (!chose && phase == Phase::Home && s_home_version == s_model_version && take_resolved(&resolved)) {
            play_resolved(resolved);
            last = now_s();
            waited = true;
            continue;
        }
        /* (Not while a theme plays: its headless player takes the commands - a Stop
         * taken here was lost, and the theme played on everywhere. Nor while a Play
         * is being found: what follows it waits.) */
        if (!chose && !s_music_on && !s_theme_on && !resolving() && phase == Phase::Home &&
            s_home_version == s_model_version) {
            remote::Command rc;
            if (remote::take(&rc)) {
                remote_idle(rc);
                last = now_s();
                waited = true;
                continue;
            }
        }
        if (chose) {
            const std::vector<jf::Item> queue = std::move(s_queue);
            s_queue.clear();
            play(chosen, from_start, shuffle, queue.empty() ? nullptr : &queue, s_queue_start);
            last = now_s();
            waited = true;
            continue;
        }
        /* Frames only while something moves; idle, the last frame stays up. */
        /* Seerr's state moves on its own (the settings show it). */
        seerr_service::poll();
        const bool seerr_moved = seerr_gen != seerr_service::generation();
        seerr_gen = seerr_service::generation();
        if (seerr_images != seerr_service::images_generation() && phase == Phase::Home) {
            seerr_images = seerr_service::images_generation();
            refresh_discover(0, true);   /* its rows carry the other pictures' URLs */
        }
        if (seerr_moved && seerr_service::take_sign_in_notice())   /* else Discover just goes */
            notify(T("Seerr: logg inn igjen under Innstillinger → Seerr"));
        /* Seerr's tab comes and goes with it (and it may have come before the home rows). */
        if ((seerr_moved || phase != last_phase) && phase == Phase::Home) {
            bool tab_gone;
            {
                std::lock_guard<std::mutex> g(s_state.lock);
                tab_gone = apply_views(s_state.views);
            }
            if (tab_gone)
                s_home->activate();
            bool failed;
            {
                std::lock_guard<std::mutex> g(s_state.lock);
                failed = s_state.discover_failed;
            }
            /* The first time it is there, or again when it comes back to rows that failed. */
            const bool again = failed && seerr_service::snapshot().state == seerr_service::State::Ready;
            refresh_discover(again ? 0 : 1e9, again);
        }
        const time_t minute = time(nullptr) / 60;
        const bool changed = in.pressed || phase != last_phase || s_model_version != last_model ||
                             gate.kind != Gate::None || seerr_moved || s_discover_version != last_discover ||
                             s_discover_appended != last_appended || minute != last_minute;
        jelly5_vr_auto(settings::get().local.vr_auto ? 1 : 0);   /* the headset on: VR, off: the TV */
        {   /* PS VR2: say what holding R3 did */
            const char *why = nullptr;
            const int ev = jelly5_vr_take_event(&why);
            if (ev == 1)
                notify(T("PS VR2: sett på hodesettet"));
            else if (ev == 2)
                notify(T("PS VR2: av"));
            else if (ev == 3)
                notify((T("PS VR2 kunne ikke starte") + std::string("\n") + vr_reason_text(why)).c_str());
        }
        if (changed || animating || idle_frames < 2 || jelly5_vr_active()) {
#ifdef JELLY5_LOG_HOST
            jelly5_vr_shot_label(screen_label());
#endif
            jelly5_vr_begin_frame();   /* in the headset: its 60 Hz slot paces the frames */
            const double now = now_s();
            const float dt = (float)std::min(0.1, now - last);
            last = now;
            animating = draw_frame(now - t0, dt);
#ifdef JELLY5_LOG_HOST   /* development builds: frame timing in the log */
            static perf::Frames ui_perf("ui");
            static double last_drawn = 0;
            const double drawn = now_s();
            /* A pause the loop chose (nothing moved, waiting for a button) is not a
             * gap; a frame that was wanted at once and came late is, and says where. */
            if (waited)
                ui_perf.pause();
            else if (last_drawn > 0 && drawn - last_drawn > 0.1)
                evo_bt("perf ui: %.0f ms between frames (this one drew in %.1f ms) on %s",
                       (drawn - last_drawn) * 1000.0, (drawn - now) * 1000.0, screen_label());
            ui_perf.note((drawn - now) * 1000.0, drawn);
            last_drawn = drawn;
#endif
            waited = false;
            idle_frames = (changed || animating) ? 0 : idle_frames + 1;
            last_phase = phase;
            last_model = s_model_version;
            last_discover = s_discover_version;
            last_appended = s_discover_appended;
            last_minute = minute;
            if ((++frames % 120) == 0)
                gfx::collect();
        } else {
            usleep(8000);
            last = now_s();
            waited = true;
        }
        if (s_saver.on())
            usleep(25000);   /* the screensaver drifts slowly: ~30 frames a second is plenty */
        /* Once a minute, what the app holds (idle too): anything that only grows
         * shows here over a long session. Development builds only. */
#ifdef JELLY5_LOG_HOST
        {
            static double last_health = 0;
            const double hnow = now_s();
            if (hnow - last_health >= 60.0) {
                last_health = hnow;
                size_t art_bytes, art_n, hashes;
                art::stats(&art_bytes, &art_n, &hashes);
                evo_bt("health: up %.0f min, art %zu MB in %zu, blurhash %zu, text %zu, pool %zu/%zu MB, clients %zu",
                       (hnow - t0) / 60.0, art_bytes >> 20, art_n, hashes, gfx::text_cache_size(),
                       gfx::pool_used() >> 20, gfx::pool_size() >> 20, s_clients.size());
                evo_log_alloc_state("ui");
            }
        }
#endif
    }
}
