/*
 * Jelly5 — Jellyfin for PS5
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Sizes and timings follow concept/style.css (.detail, .dtop, .pills,
 * .card.ep, .card.cast).
 */
#include "ui/detail.h"
#include "app/spawn.h"
#include "jelly5_playback.h"
#include "app/i18n.h"
#include "app/seerr_service.h"
#include "app/settings.h"
#include "app/syncplay.h"

#include "gfx/art.h"
#include "nuvio_input.h"
#include "ui/item_menu.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace ui {
namespace {

constexpr float kTopH = 880;                    /* the info block before the sections */
constexpr float kEpW = 480, kEpH = 270, kEpGap = 32;
constexpr float kCastD = 170, kCastGap = 32;
constexpr float kSimW = 400, kSimH = 225, kSimGap = 32;
constexpr float kSeasonsH = 84, kEpisodesH = 470, kExtrasH = 340, kCastH = 330, kSimilarH = 340;

std::string runtime_label(int64_t ticks)
{
    const int min = (int)(ticks / jf::kTicksPerSecond / 60);
    if (min <= 0)
        return std::string();
    char b[32];
    if (min >= 60 && min % 60 == 0)
        std::snprintf(b, sizeof b, T("%d t"), min / 60);
    else if (min >= 60)
        std::snprintf(b, sizeof b, T("%d t %d min"), min / 60, min % 60);
    else
        std::snprintf(b, sizeof b, "%d min", min);
    return b;
}

std::string ep_code(const jf::Item &e)
{
    char b[32];
    std::snprintf(b, sizeof b, "S%d:E%d", e.parent_index, e.index);
    return b;
}

/* 4K/HD, HDR10/HLG/Dolby Vision, Atmos/7.1/5.1, CC, from the media streams. */
std::vector<std::string> badges(const jf::Detail &d)
{
    std::vector<std::string> out;
    const jf::MediaStream *video = nullptr, *audio = nullptr;
    bool subs = false;
    for (const auto &s : d.streams) {
        if (s.type == "Video" && !video)
            video = &s;
        if (s.type == "Audio" && (!audio || s.is_default))
            audio = &s;
        if (s.type == "Subtitle")
            subs = true;
    }
    if (video) {
        if (video->width >= 3200)
            out.push_back("4K");
        else if (video->width >= 1200)
            out.push_back("HD");
        if (video->video_range_type.find("DOVI") != std::string::npos)
            out.push_back("Dolby Vision");
        else if (video->video_range == "HDR")
            out.push_back(video->video_range_type.find("HLG") != std::string::npos ? "HLG" : "HDR10");
    }
    if (audio) {
        if ((audio->display_title + audio->profile).find("Atmos") != std::string::npos)
            out.push_back("Atmos");
        else if (audio->channels >= 8)
            out.push_back("7.1");
        else if (audio->channels >= 6)
            out.push_back("5.1");
    }
    if (subs)
        out.push_back("CC");
    return out;
}

std::vector<jf::Person> cast_of(const jf::Detail &d)
{
    std::vector<jf::Person> out;
    std::set<std::string> seen;
    for (const auto &p : d.people)
        if ((p.type == "Actor" || p.type == "Director" || p.type == "GuestStar") && seen.insert(p.id).second &&
            out.size() < 24)
            out.push_back(p);
    return out;
}

/* Horizontal row scroll: the focused card at the left edge until the row ends. */
float row_target(int index, int count, float card_w, float gap)
{
    const float max_scroll = std::max(0.f, count * (card_w + gap) - gap - (gfx::W - 2 * kPad));
    return std::min(max_scroll, index * (card_w + gap));
}

} // namespace

/* Page data by item id: what was fetched (or prefetched) last, newest first. */
namespace {
std::mutex s_cache_lock;
std::list<std::string> s_cache_order;
std::map<std::string, std::shared_ptr<void>> s_cache;     /* holds Detail::Content */
std::set<std::string> s_inflight;

/* Per user: what one account has watched or liked never shows on another's page. */
std::string cache_key(const jf::Client &c, const std::string &id) { return c.user_id() + "/" + id; }
}

/* Everything the page shows, the requests in parallel. */
Detail::Content Detail::fetch(jf::Client &c, const jf::Item &base)
{
    Content out;
    out.item = base;
    jf::Detail detail;
    jf::Item item = base;
    bool got = false;
    std::vector<jf::Item> similar, seasons, resume, next, all_episodes;
    const bool series = base.type == "Series", boxset = base.type == "BoxSet";
    std::vector<std::function<void()>> jobs;
    jobs.emplace_back([&] { got = c.item(base.id, &item, &detail); });
    if (boxset)   /* a collection's own titles take the place of "more like this" */
        jobs.emplace_back([&] { similar = c.children(base.id, "PremiereDate,ProductionYear,SortName", 200); });
    else
        jobs.emplace_back([&] { similar = c.similar(base.id, 16); });
    if (series) {
        jobs.emplace_back([&] { seasons = c.seasons(base.id); });
        jobs.emplace_back([&] { resume = c.resume(1, base.id); });
        jobs.emplace_back([&] { next = c.next_up(1, base.id); });
        jobs.emplace_back([&] { all_episodes = c.episodes(base.id, std::string()); });
    }
    jelly5::run_all(jobs);
    if (got && item.special_features > 0)
        out.extras = c.special_features(base.id);
    if (got && item.local_trailers > 0) {
        const std::vector<jf::Item> trailers = c.local_trailers(base.id);
        if (!trailers.empty()) {
            out.trailer = trailers.front();
            out.have_trailer = true;
        }
    }
    if (got) {
        out.item = item;
        out.detail = std::move(detail);
        out.have_detail = true;
    }
    out.similar = std::move(similar);
    out.seasons = std::move(seasons);
    out.all_episodes = std::move(all_episodes);
    if (boxset) {
        /* Play: the first title not yet watched, else the first. */
        for (const jf::Item &t : out.similar)
            if (!t.played) {
                out.target = t;
                out.have_target = true;
                break;
            }
        if (!out.have_target && !out.similar.empty()) {
            out.target = out.similar.front();
            out.have_target = true;
        }
    } else if (!series) {
        out.target = out.item;
        out.have_target = true;
    } else {
        /* Play continues a started episode, else the next one, else the first. */
        std::vector<jf::Item> &t = !resume.empty() ? resume : next;
        if (t.empty() && !out.all_episodes.empty())
            t.push_back(out.all_episodes.front());
        if (!t.empty()) {
            out.target = t.front();
            out.have_target = true;
        }
    }
    return out;
}

static void cache_put(const std::string &key, const Detail::Content &content);

void Detail::prefetch(jf::Client &client, const jf::Item &item)
{
    if (item.id.empty() || (item.type != "Movie" && item.type != "Series" && item.type != "BoxSet"))
        return;
    {
        std::lock_guard<std::mutex> g(s_cache_lock);
        const std::string key = cache_key(client, item.id);
        if (s_cache.count(key) || s_inflight.count(key) || s_inflight.size() >= 2)
            return;
        s_inflight.insert(key);
    }
    jf::Client *c = &client;
    const jf::Item base = item;
    const bool started = jelly5::spawn([c, base] {
        Content content = fetch(*c, base);
        const std::string key = cache_key(*c, base.id);
        cache_put(key, content);
        std::lock_guard<std::mutex> g(s_cache_lock);
        s_inflight.erase(key);
    });
    if (!started) {   /* no thread: not in flight, a later prefetch may try again */
        std::lock_guard<std::mutex> g(s_cache_lock);
        s_inflight.erase(cache_key(client, item.id));
    }
}

static void cache_put(const std::string &key, const Detail::Content &content)
{
    std::lock_guard<std::mutex> g(s_cache_lock);
    s_cache[key] = std::make_shared<Detail::Content>(content);
    s_cache_order.remove(key);
    s_cache_order.push_front(key);
    while (s_cache_order.size() > 40) {
        s_cache.erase(s_cache_order.back());
        s_cache_order.pop_back();
    }
}

Detail::Detail(jf::Client &client, const jf::Item &item) : m_client(client)
{
    m_data->c.item = item;
    {
        std::lock_guard<std::mutex> g(s_cache_lock);
        auto it = s_cache.find(cache_key(client, item.id));
        if (it != s_cache.end())
            m_data->c = *std::static_pointer_cast<Content>(it->second);   /* instant; refreshed below */
    }
    m_view = m_data->c;
}

void Detail::activate()
{
    std::shared_ptr<Data> d = m_data;
    jf::Client *c = &m_client;
    const jf::Item base = m_view.item;
    const bool seerr = base.type == "Series" && seerr_service::ready();
    if (seerr) {   /* from now: a frame before the page has loaded must not look it up as well */
        std::lock_guard<std::mutex> g(d->lock);
        d->seerr_pending = true;
    }
    const bool started = jelly5::spawn([d, c, base, seerr] {
        jelly5_wait_reports(4000);   /* back from playing: the stop report first */
        Content fresh = fetch(*c, base);
        cache_put(cache_key(*c, base.id), fresh);
        const jf::Item item = fresh.item;
        {
            std::lock_guard<std::mutex> g(d->lock);
            d->c = std::move(fresh);
        }
        if (item.type == "Series")   /* after the page: Seerr never holds it up */
            look_up_in_seerr(d, item);
        else if (seerr) {
            std::lock_guard<std::mutex> g(d->lock);
            d->seerr_pending = false;
        }
    });
    if (!started && seerr) {   /* no thread: the page keeps what it has */
        std::lock_guard<std::mutex> g(d->lock);
        d->seerr_pending = false;
    }
}

/* The series in Seerr, by its TMDB id (or by its TVDB id, which Seerr's search
 * takes as "tvdb:<id>"). Nothing when Seerr is off or not signed in. */
void Detail::look_up_in_seerr(const std::shared_ptr<Data> &d, const jf::Item &series)
{
    std::shared_ptr<seerr::Client> sc = seerr_service::client();
    {
        std::lock_guard<std::mutex> g(d->lock);
        d->seerr_pending = sc && !(series.tmdb_id.empty() && series.tvdb_id.empty());
        if (!d->seerr_pending)
            return;   /* (pending ends on every way out) */
    }
    int tmdb = std::atoi(series.tmdb_id.c_str());
    if (tmdb <= 0)
        for (const seerr::Title &t : sc->search("tvdb:" + series.tvdb_id))
            if (t.tv) {
                tmdb = t.id;
                break;
            }
    seerr::Detail sd;
    const bool ok = tmdb > 0 && sc->tv(tmdb, &sd);
    if (!ok && (sc->last_status() == 401 || sc->last_status() == 403))
        seerr_service::session_lost(sc.get());
    std::lock_guard<std::mutex> g(d->lock);
    d->seerr_pending = false;
    if (ok) {
        d->seerr = std::move(sd);
        d->have_seerr = true;
    }
}

void Detail::select_episodes()
{
    m_eps.clear();
    if (m_view.seasons.empty())
        return;
    m_season = std::max(0, std::min(m_season, (int)m_view.seasons.size() - 1));
    const jf::Item &season = m_view.seasons[m_season];
    for (const jf::Item &e : m_view.all_episodes)
        if (e.season_id == season.id || (e.season_id.empty() && e.parent_index == season.index))
            m_eps.push_back(e);
}

/* The picker moved: its season's episodes show at once, on the episode to
 * continue when it is in that season, else the first. */
void Detail::season_moved()
{
    select_episodes();
    m_episode = 0;
    for (size_t i = 0; i < m_eps.size(); i++)
        if (m_view.have_target && m_eps[i].id == m_view.target.id)
            m_episode = (int)i;
    m_scroll[Episodes].snap(row_target(m_episode, (int)m_eps.size(), kEpW, kEpGap));
}

std::vector<Detail::Zone> Detail::zones() const
{
    std::vector<Zone> z{Buttons};
    if (!m_view.seasons.empty()) {
        z.push_back(Seasons);
        if (!m_eps.empty())
            z.push_back(Episodes);
    }
    if (!m_view.extras.empty())
        z.push_back(Extras);
    if (!cast_of(m_view.detail).empty())
        z.push_back(Cast);
    if (!m_view.similar.empty())
        z.push_back(Similar);
    return z;
}

std::vector<jf::Version> Detail::versions() const
{
    return m_view.have_target && m_view.target.id == m_view.item.id ? m_view.detail.versions
                                                                     : std::vector<jf::Version>();
}

bool Detail::can_ask_seerr() const
{
    if (!m_have_seerr || m_view.item.type != "Series")
        return false;
    const seerr_service::Snapshot s = seerr_service::snapshot();
    return s.state == seerr_service::State::Ready && RequestSheet::offers(m_seerr, s.user, s.settings);
}

/* The buttons never change with Seerr's answer: asking for more seasons is in
 * Options' menu (the PS5's way), not a button that comes and goes. */
std::vector<Detail::Button> Detail::buttons() const
{
    std::vector<Button> b;
    /* Play from the start for what can be played, so the row does not shift when
     * the page has loaded and knows what Play plays (it does nothing until then). */
    const std::string &t = m_view.item.type;
    const bool playable = t == "Movie" || t == "Series" || t == "Season" || t == "Episode" || t == "Video" ||
                          t == "MusicVideo";
    if (m_view.have_target || (!m_view.have_detail && playable))
        b.push_back(PlayButton);
    if (m_view.have_target && m_view.target.position_ticks > 0)
        b.push_back(RestartButton);
    /* Tilfeldig: two episodes to mix at least (counted, not copied: every frame). Not in a
     * SyncPlay group: the group plays one title, not the chain after it. */
    if (t == "Series" && !syncplay::active() && !m_view.have_detail) {
        b.push_back(ShuffleButton);   /* (as Play: the row keeps its place while the page loads; a
                                       * series with under two episodes then loses it) */
    } else if (t == "Series" && !syncplay::active()) {
        int n = 0;
        for (const jf::Item &e : m_view.all_episodes)
            if (jelly5_shufflable(e) && ++n >= 2) {
                b.push_back(ShuffleButton);
                break;
            }
    }
    if (m_view.have_trailer)
        b.push_back(TrailerButton);
    if (m_view.item.type != "BoxSet")
        b.push_back(WatchedButton);
    b.push_back(FavouriteButton);
    return b;
}

std::vector<jf::Item> Detail::shuffle_episodes() const
{
    std::vector<jf::Item> eps;
    for (const jf::Item &e : m_view.all_episodes)
        if (jelly5_shufflable(e))
            eps.push_back(e);
    return eps;
}

/* The focus stays on the same button when the row changes under it; when that
 * button goes, on the first (Play), never on one to its right (a press there
 * could mark the series watched). */
void Detail::sync_button()
{
    const std::vector<Button> b = buttons();
    if (b.empty())
        return;
    if (m_button_id >= 0) {
        const auto it = std::find(b.begin(), b.end(), (Button)m_button_id);
        m_button = it != b.end() ? (int)(it - b.begin()) : 0;
    }
    m_button = std::max(0, std::min(m_button, (int)b.size() - 1));
    m_button_id = (int)b[m_button];
}

float Detail::zone_top(Zone z) const
{
    float y = kTopH;
    for (Zone k : zones()) {
        if (k == Buttons)
            continue;
        if (k == z)
            return y;
        y += k == Seasons ? kSeasonsH : k == Episodes ? kEpisodesH : k == Extras ? kExtrasH : k == Cast ? kCastH : kSimilarH;
    }
    return y;
}

/* A change shown at once on this page (and in its cache). whole: the page's own
 * title, so a series marks all its episodes. */
void Detail::apply_local(const UserDataChange &ch, bool whole)
{
    std::lock_guard<std::mutex> g(m_data->lock);
    Content &c = m_data->c;
    apply_change(c.item, ch);
    apply_change(c.target, ch);
    for (jf::Item &e : c.all_episodes) {
        apply_change(e, ch);
        if (whole && ch.played_set && c.item.type == "Series") {
            e.played = ch.played;
            e.position_ticks = 0;
            e.played_percent = 0;
        }
    }
    /* Play's episode as the server now has it (nothing started: the first), not
     * the "Fortsett" of before. A refetch here could beat the write to the server. */
    if (whole && ch.played_set && c.item.type == "Series") {
        if (!c.all_episodes.empty()) {
            c.target = c.all_episodes.front();
            c.have_target = true;
        } else {
            c.target.position_ticks = 0;
            c.target.played_percent = 0;
        }
    }
    for (jf::Item &t : c.similar)
        apply_change(t, ch);
    m_view = c;
    select_episodes();
}

Action Detail::input(uint32_t p)
{
    Action a;
    if (m_sheet.active()) {
        m_sheet.input(p);
        return a;
    }
    if (m_menu.active()) {   /* Options' menu: mark as seen, a version, or ask Seerr for more seasons */
        m_menu.input(p, &a);
        if (a.kind == Action::Play) {   /* a version of the title: as Play would play it (its resume point) */
            const std::string version = a.item.media_source_id;
            a.item = m_view.target;
            a.item.media_source_id = version;
            a.kind = m_version_play;
        } else if (m_menu.take_ask()) {
            const seerr_service::Snapshot s = seerr_service::snapshot();
            m_sheet.open(m_seerr, s.user, s.settings);
        } else if (a.kind == Action::Changed) {
            if (m_menu_zone == Episodes) {
                apply_local(a.change, false);
            } else if (m_menu_zone == Seasons) {
                /* The whole season: Jellyfin marks every episode in it. Into the page's
                 * data (each frame copies it): the view alone forgot it at once. By its
                 * id: the data may have been reloaded since the menu opened. */
                std::lock_guard<std::mutex> g(m_data->lock);
                Content &c = m_data->c;
                const auto season = std::find_if(c.seasons.begin(), c.seasons.end(),
                                                 [&](const jf::Item &s) { return s.id == a.change.id; });
                if (season != c.seasons.end()) {
                    season->played = a.change.played;
                    auto in_season = [&](const jf::Item &e) {
                        return e.season_id == season->id || (e.season_id.empty() && e.parent_index == season->index);
                    };
                    auto mark = [&](jf::Item &e) {
                        e.played = a.change.played;
                        if (a.change.played)
                            e.played_percent = 0, e.position_ticks = 0;
                    };
                    for (jf::Item &e : c.all_episodes)
                        if (in_season(e))
                            mark(e);
                    if (c.have_target && in_season(c.target))   /* "Fortsett"/"Spill av" names it too */
                        mark(c.target);
                    m_view = c;
                    select_episodes();
                }
            }
        }
        return a;
    }
    sync_button();
    const std::vector<Zone> zs = zones();
    const auto zi = std::find(zs.begin(), zs.end(), m_zone) - zs.begin();
    const int nb = (int)buttons().size();
    if (p & NUVIO_BTN_DOWN) {
        if (zi + 1 < (long)zs.size())
            m_zone = zs[zi + 1];
    } else if (p & NUVIO_BTN_UP) {
        if (zi > 0)
            m_zone = zs[zi - 1];
    } else if (p & NUVIO_BTN_CIRCLE) {
        if (m_zone != Buttons)
            m_zone = Buttons;
        else
            a.kind = Action::Back;
    } else if (p & (NUVIO_BTN_LEFT | NUVIO_BTN_RIGHT)) {
        const int d = (p & NUVIO_BTN_RIGHT) ? 1 : -1;
        auto move = [d](int &i, int n) { i = std::max(0, std::min(n - 1, i + d)); };
        switch (m_zone) {
        case Buttons:
            move(m_button, nb);
            if (m_button < nb)
                m_button_id = (int)buttons()[m_button];
            break;
        case Seasons: {
            const int before = m_season;
            move(m_season, (int)m_view.seasons.size());
            m_season_picked = true;
            if (m_season != before)
                season_moved();
            break;
        }
        case Episodes:
            move(m_episode, (int)m_eps.size());
            m_season_picked = true;
            break;
        case Extras: move(m_extra, (int)m_view.extras.size()); break;
        case Cast: move(m_cast, (int)cast_of(m_view.detail).size()); break;
        case Similar: move(m_similar, (int)m_view.similar.size()); break;
        default: break;
        }
    } else if (p & NUVIO_BTN_OPTIONS) {   /* the focused part's menu */
        m_menu_zone = m_zone;
        if (m_zone == Episodes && m_episode < (int)m_eps.size())
            m_menu.open_actions(m_eps[m_episode], true, can_ask_seerr());
        else if (m_zone == Seasons && m_season < (int)m_view.seasons.size())
            m_menu.open_actions(m_view.seasons[m_season], true, can_ask_seerr());
        else if (m_zone == Buttons) {   /* "Merk som sett" is a button here: the versions and Seerr's */
            m_version_play = Action::Play;
            m_menu.open_actions(m_view.item, false, can_ask_seerr(), versions());
        }
    } else if (p & NUVIO_BTN_CROSS) {
        switch (m_zone) {
        case Buttons: {
            const std::vector<Button> b = buttons();
            const Button btn = b[std::min(m_button, nb - 1)];
            if (btn == FavouriteButton || btn == WatchedButton) {
                /* Shown here at once; the app writes it and refreshes the home rows. */
                UserDataChange &ch = a.change;
                ch.id = m_view.item.id;
                if (btn == FavouriteButton) {
                    ch.favorite_set = true;
                    ch.favorite = !m_view.item.favorite;
                } else {
                    ch.played_set = true;
                    ch.played = !m_view.item.played;
                }
                a.kind = Action::Changed;
                a.item = m_view.item;
                apply_local(ch, true);
            } else if (btn == TrailerButton) {
                a.kind = Action::PlayFromStart;
                a.item = m_view.trailer;
            } else if (btn == ShuffleButton) {
                /* A random episode first; playback mixes the rest after it. The
                 * server's best version: no version menu, whatever ask_version says. */
                const std::vector<jf::Item> eps = shuffle_episodes();
                if (!eps.empty() && !syncplay::active()) {
                    a.kind = Action::PlayShuffled;
                    a.item = eps[jelly5_random_below(eps.size())];
                    a.item.position_ticks = 0;
                }
            } else if (m_view.have_target) {
                a.kind = btn == RestartButton ? Action::PlayFromStart : Action::Play;
                a.item = m_view.target;
                if (settings::get().local.ask_version) {   /* which one, first */
                    const std::vector<jf::Version> v = versions();
                    if (v.size() > 1) {
                        m_version_play = a.kind;
                        m_menu.open_versions(m_view.target, v);
                        a = Action();
                    }
                }
            }
            break;
        }
        case Episodes:
            if (m_episode < (int)m_eps.size()) {
                a.kind = Action::Play;
                a.item = m_eps[m_episode];
            }
            break;
        case Extras:
            if (m_extra < (int)m_view.extras.size()) {
                a.kind = Action::PlayFromStart;
                a.item = m_view.extras[m_extra];
            }
            break;
        case Cast: {
            const std::vector<jf::Person> cast = cast_of(m_view.detail);
            if (m_cast < (int)cast.size()) {
                const jf::Person &p = cast[m_cast];
                a.kind = Action::Open;
                a.item.id = p.id;
                a.item.name = p.name;
                a.item.type = "Person";
                a.item.primary_tag = p.image_tag;
                a.item.primary_blurhash = p.blurhash;
            }
            break;
        }
        case Similar:
            if (m_similar < (int)m_view.similar.size()) {
                a.kind = Action::Open;
                a.item = m_view.similar[m_similar];
            }
            break;
        default:
            break;
        }
    }
    return a;
}

void Detail::draw_top(float y0, float dt)
{
    const jf::Item &it = m_view.item;
    const bool series = it.type == "Series";

    /* Logo (fades in; nothing until then) or the title: also when the logo
     * could not be had. */
    const std::string logo = m_client.image_url(it.logo_owner, "Logo", it.logo_tag, 900);
    const float title_bottom = y0 + 380;
    if (!logo.empty() && !art::failed(logo)) {
        if (const gfx::Texture *t = art::get(logo, 900, 900)) {
            const float iw = (float)gfx::texture_width(t), ih = (float)gfx::texture_height(t);
            const float k = std::min(800.f / iw, 210.f / ih);
            const gfx::Rect lr{kPad, title_bottom - ih * k, iw * k, ih * k};
            if (gfx::vr_scene())
                gfx::vr_depth(0.16f);   /* PS VR2: the logo floats out in front */
            gfx::image(lr, t, art::fade(logo), 0, false);
            if (gfx::vr_scene())
                gfx::vr_depth(0.04f);
        }
    } else {
        gfx::text(kPad, title_bottom - 20, it.name, {gfx::Bold, 84, 1500}, kText);
    }

    /* Meta: rating, year, runtime or seasons, genres, age rating, tech badges. */
    const float my = y0 + 440;
    float x = kPad;
    const gfx::TextStyle meta{gfx::Medium, 24};
    bool first = true;
    auto sep = [&] {
        if (!first) {
            gfx::fill({x + 12, my - 10, 5, 5}, kText3, 2.5f);
            x += 29;
        }
        first = false;
    };
    if (it.community_rating > 0 && settings::get().local.show_ratings) {
        char r[16];
        std::snprintf(r, sizeof r, "\xE2\x98\x85 %.1f", it.community_rating);
        sep();
        x += gfx::text(x, my, r, meta, 0xfff5c518u);
    }
    if (it.year) {
        sep();
        x += gfx::text(x, my, std::to_string(it.year), meta, kText2);
    }
    if (series && !m_view.seasons.empty()) {
        sep();
        const size_t n = m_view.seasons.size();
        x += gfx::text(x, my, TN(n, "%d sesong", "%d sesonger"), meta, kText2);
    } else if (!series && it.runtime_ticks > 0) {
        sep();
        x += gfx::text(x, my, runtime_label(it.runtime_ticks), meta, kText2);
    }
    if (!it.genres.empty()) {
        sep();
        std::string g = it.genres[0];
        for (size_t i = 1; i < it.genres.size() && i < 3; i++)
            g += " \xC2\xB7 " + it.genres[i];
        x += gfx::text(x, my, g, meta, kText2);
    }
    std::vector<std::string> tags;
    if (!it.official_rating.empty())
        tags.push_back(it.official_rating);
    for (const auto &b : badges(m_view.detail))
        tags.push_back(b);
    x += 16;
    for (const auto &tag : tags) {
        const gfx::TextStyle bs{gfx::Bold, 17};
        const float bw = gfx::text_width(tag, bs) + 18;
        const bool solid = tag == "4K" || tag == "Dolby Vision";
        gfx::fill({x, my - 22, bw, 30}, solid ? 0xe6ffffffu : 0x73ffffffu, 6);
        if (!solid)
            gfx::fill({x + 1.5f, my - 20.5f, bw - 3, 27}, 0xd90d0d12u, 5);
        gfx::text(x + 9, my - 1, tag, bs, solid ? 0xff000000u : kText);
        x += bw + 10;
    }

    float y = my + 52;
    if (!m_view.detail.tagline.empty()) {
        gfx::text(kPad, y, m_view.detail.tagline, {gfx::Medium, 26, 900}, 0xe6f5f5f7u);
        y += 44;
    }
    gfx::text(kPad, y, it.overview, {gfx::Regular, 26, 860, 3, 37.7f}, kText2);

    /* Buttons. */
    const float by = y0 + 668;
    sync_button();
    const std::vector<Button> bs = buttons();
    /* Glass buttons: the panes, then the focus drop over them, then their labels. */
    if (m_zone != Buttons || m_sheet.active())
        m_btn_drop.hide();
    /* Pass -1 only measures: a row wider than the screen (a long language) drops
     * the Play button's "12 min left" and keeps its progress bar. */
    bool short_play = false;
    float row_end = kPad;   /* where the buttons end */
    for (int pass = -1; pass < 2; pass++) {
    if (pass == 1)
        m_btn_drop.draw(dt, 1.f, &m_animating, 16);
    float bx = kPad;
    for (size_t i = 0; i < bs.size(); i++) {
        const bool focus = m_zone == Buttons && !m_sheet.active() && (int)i == std::min(m_button, (int)bs.size() - 1);
        const gfx::TextStyle st{gfx::Bold, 26};
        std::string label, sub;
        float pct = -1;
        if (bs[i] == PlayButton) {
            const jf::Item &t = m_view.target;
            const bool resume = m_view.have_target && t.position_ticks > 0 && t.runtime_ticks > 0;
            label = resume ? T("Fortsett") : T("Spill av");
            if (m_view.have_target && t.type == "Episode")
                label += "  " + ep_code(t);
            if (resume) {
                pct = (float)t.position_ticks / (float)t.runtime_ticks;
                const int left = (int)((t.runtime_ticks - t.position_ticks) / jf::kTicksPerSecond / 60);
                if (!short_play)
                    sub = TN(std::max(1, left), "%d min igjen", "%d min igjen");
            }
        }
        float w = 76;
        if (bs[i] == WatchedButton)
            w = gfx::text_width(m_view.item.played ? T("Sett") : T("Merk som sett"), st) + 64 + 34;
        if (bs[i] == RestartButton)
            w = gfx::text_width(T("Fra start"), st) + 64;
        if (bs[i] == ShuffleButton)
            w = gfx::text_width(T("Tilfeldig"), st) + 64;
        if (bs[i] == TrailerButton)
            w = gfx::text_width("Trailer", st) + 64;
        if (bs[i] == PlayButton)
            w = 40 + 30 + 14 + gfx::text_width(label, st) +
                (pct >= 0 ? 14 + 90 + (sub.empty() ? 0 : 14 + gfx::text_width(sub, {gfx::Medium, 24})) : 0) + 40;
        const float k = 1.f;
        const gfx::Rect r{bx, by, w, 76};
        if (pass < 0) {
            bx += w + 20;
            row_end = bx - 20;
            if (i + 1 == bs.size())
                short_play = bx - 20 > gfx::W - kPad;
            continue;
        }
        if (pass == 0) {
            glass_panel(r, 16, 1.f, false);
            if (focus)
                m_btn_drop.to(r, (int)bs[i], 0, by);
            bx += w + 20;
            continue;
        }
        const uint32_t fg = kText;
        const float cy = r.y + r.h / 2;
        if (bs[i] == PlayButton) {
            for (int s = 0; s < 14; s++)   /* play glyph */
                gfx::fill({r.x + 40 * k + s * 1.5f, cy - (14 - s), 1.5f, (14 - s) * 2.f}, fg);
            float tx = r.x + (40 + 30 + 14) * k;
            tx += gfx::text(tx, cy + 9, label, st, fg);
            if (pct >= 0) {
                tx += 14;
                gfx::fill({tx, cy - 3, 90, 6}, 0x40ffffffu, 3);
                gfx::fill({tx, cy - 3, 90 * pct, 6}, fg, 3);
                if (!sub.empty())
                    gfx::text(tx + 104, cy + 8, sub, {gfx::Medium, 24}, alpha(fg, 0.75f));
            }
        } else if (bs[i] == RestartButton) {
            gfx::text(r.x + r.w / 2, cy + 9, T("Fra start"), st, fg, 1);
        } else if (bs[i] == ShuffleButton) {
            gfx::text(r.x + r.w / 2, cy + 9, T("Tilfeldig"), st, fg, 1);
        } else if (bs[i] == TrailerButton) {
            gfx::text(r.x + r.w / 2, cy + 9, "Trailer", st, fg, 1);
        } else if (bs[i] == WatchedButton) {
            /* A check from small squares along its two strokes. */
            const bool seen = m_view.item.played;
            const uint32_t cc = seen ? 0xff30d158u : alpha(fg, 0.85f);
            const float gx = r.x + 30 * k, gy = cy + 2;
            for (int s = 0; s < 6; s++)
                gfx::fill({gx + s * 1.6f, gy - 4 + s * 1.6f, 3.2f, 3.2f}, cc, 1.f);
            for (int s = 0; s < 11; s++)
                gfx::fill({gx + 8 + s * 1.6f, gy + 4 - s * 1.8f, 3.2f, 3.2f}, cc, 1.f);
            gfx::text(r.x + 30 * k + 34, cy + 9, seen ? T("Sett") : T("Merk som sett"), st, fg);
        } else {
            /* A heart from two discs and a stack of shrinking bars (no glyph needed). */
            const bool fav = m_view.item.favorite;
            const uint32_t hc = fav ? 0xffff5a7au : alpha(fg, 0.85f);
            const float hx = r.x + r.w / 2, hy = cy - 4;
            gfx::fill({hx - 13, hy - 9, 15, 15}, hc, 7.5f);
            gfx::fill({hx - 2, hy - 9, 15, 15}, hc, 7.5f);
            for (int s = 0; s < 12; s++)
                gfx::fill({hx - 13 + s * 1.1f, hy + s * 1.15f, 26 - s * 2.2f, 1.6f}, hc);
        }
        bx += w + 20;
    }
    }
    /* A title with several versions: Options lists them (said, or no one finds it). */
    if (m_zone == Buttons && !m_sheet.active() && !m_menu.active()) {
        const size_t nv = versions().size();
        const std::string what = TN((int)nv, "%d versjon", "%d versjoner");
        const float hw = pad_hint_width(PadButton::Options, what, 26);
        if (nv > 1 && hw < gfx::W - kPad - row_end - 40)
            draw_pad_hint(gfx::W - kPad - hw, by + 38, PadButton::Options, what, 26);
    }

    /* Credits. */
    std::string with, dir;
    int actors = 0;
    for (const auto &p : m_view.detail.people) {
        if (p.type == "Actor" && actors < 4)
            with += (actors++ ? ", " : "") + p.name;
        if (p.type == "Director" && dir.size() < 80)
            dir += (dir.empty() ? "" : ", ") + p.name;
    }
    float cy = by + 76 + 46;
    const gfx::TextStyle cs{gfx::Regular, 21, 1100};
    auto credit = [&](const char *head, const std::string &v) {
        if (v.empty())
            return;
        const float hw = gfx::text(kPad, cy, head, {gfx::SemiBold, 21}, kText2);
        gfx::text(kPad + hw + 8, cy, v, cs, kText3);
        cy += 32;
    };
    credit(T("Med:"), with);
    credit(T("Regi:"), dir);
    if (!m_view.detail.studios.empty())
        credit(series ? T("Kanal:") : "Studio:", m_view.detail.studios[0]);
}

void Detail::draw_sections(float dt)
{
    const float off = m_page.value;
    const auto vis = [](float y, float h) { return y < gfx::H + gfx::margin_y() + 20 && y + h > -40 - gfx::margin_y(); };

    /* Seasons: pills; the picked one is loaded after 250 ms of rest. */
    if (!m_view.seasons.empty()) {
        const float y = zone_top(Seasons) - off;
        if (vis(y, kSeasonsH)) {
            /* One glass bar of seasons (like the top bar), the drop on the picked one.
             * With more than fit, the bar stops short of the Options hint and its
             * pills scroll inside it, the picked one kept in view. */
            const gfx::TextStyle st{gfx::SemiBold, 23};
            const size_t n = m_view.seasons.size();
            std::vector<float> px(n), pw(n);
            float total = 6;
            for (size_t i = 0; i < n; i++) {
                px[i] = total;
                pw[i] = gfx::text_width(m_view.seasons[i].name, st) + 56;
                total += pw[i] + 6;
            }
            float hint_w = 0;
            hint_w = pad_hint_width(PadButton::Options, T("Valg"), 26);   /* Options: the menu (as the PS5 calls it) */
            const float bar_w = std::min(total + 6, gfx::W - 2 * kPad - hint_w - 34);   /* 40 clear of the hint */
            const float inner = bar_w - 12;   /* where the pills show */
            const float pick = px[std::min((size_t)m_season, n - 1)] + pw[std::min((size_t)m_season, n - 1)] / 2;
            m_scroll[Seasons].to(std::max(0.f, std::min(total - 6 - inner, pick - inner / 2)));
            if (m_scroll[Seasons].step(dt, 12.f))
                m_animating = true;
            const float sx = m_scroll[Seasons].value;
            glass_panel({kPad - 6, y - 6, bar_w, 66}, 33, 1.f, false);
            /* The drop is never cut (the picked season is always in view, and its bounce
             * may reach past the bar); only the labels of an overflowing bar are. */
            for (size_t i = 0; i < n; i++)
                if ((int)i == m_season)
                    m_season_drop.to({kPad - 6 + px[i] - sx, y, pw[i], 54}, (int)i, -sx, y);
            m_season_drop.draw(dt, m_zone == Seasons ? 1.f : 0.55f, &m_animating);
            const bool clip = total - 6 > inner;
            const gfx::Rect bar_view{kPad - 6, y - 6, bar_w, 66};
            if (clip) {
                gfx::push_scissor(bar_view);
                gfx::push_fade_mask(bar_view, 0, 0, edge_fade(sx, 64), edge_fade(total - 6 - inner - sx, 64));   /* the labels fade out where more lie beyond */
            }
            for (size_t i = 0; i < n; i++) {
                const float x = kPad - 6 + px[i] - sx;
                if (x > kPad + inner + 6 || x + pw[i] < kPad - 6)
                    continue;
                const bool on = (int)i == m_season;
                gfx::text(x + pw[i] / 2, y + 27 + 8, m_view.seasons[i].name, on ? gfx::TextStyle{gfx::Bold, 23} : st,
                          on ? kText : kText2, 1);
            }
            if (clip) {
                gfx::pop_fade_mask();
                gfx::pop_scissor();
            }
            if ((m_zone == Episodes && m_episode < (int)m_eps.size()) ||
                (m_zone == Seasons && m_season < (int)m_view.seasons.size())) {   /* Options opens the menu here */
                const std::string what = T("Valg");
                draw_pad_hint(gfx::W - kPad - pad_hint_width(PadButton::Options, what, 26), y + 27,
                              PadButton::Options, what, 26);
            }
        }
    }

    /* Episodes: stills with title, runtime and overview. */
    if (!m_eps.empty()) {
        const float y = zone_top(Episodes) - off;
        m_scroll[Episodes].to(row_target(m_episode, (int)m_eps.size(), kEpW, kEpGap));
        if (m_scroll[Episodes].step(dt, 12.f))
            m_animating = true;
        if (vis(y, kEpisodesH)) {
            for (int pass = 0; pass < 2; pass++)
                for (size_t i = 0; i < m_eps.size(); i++) {
                    const jf::Item &e = m_eps[i];
                    const bool focus = m_zone == Episodes && (int)i == m_episode;
                    if ((pass == 0) == focus)
                        continue;
                    const float x = kPad + i * (kEpW + kEpGap) - m_scroll[Episodes].value;
                    if (x > gfx::W + gfx::margin_x() || x + kEpW < -40 - gfx::margin_x())
                        continue;
                    const float lift = m_lifts.step("ep" + e.id, focus, dt, &m_animating);
                    const float k = 1.f + 0.1f * lift;
                    const gfx::Rect r{x - kEpW * (k - 1) / 2, y - kEpH * (k - 1) / 2, kEpW * k, kEpH * k};
                    if (lift > 0.01f)
                        gfx::shadow(r, 14 * k, 26, 0.3f * lift, 10 * lift);
                    art::draw(r, landscape_url(m_client, e, 640), e.primary_blurhash, 640, 360, 14 * k);
                    if (e.played_percent > 0 && e.played_percent < 100) {
                        gfx::fill({r.x + 18, r.y + r.h - 22, r.w - 36, 6}, 0x47ffffffu, 3);
                        gfx::fill({r.x + 18, r.y + r.h - 22, (r.w - 36) * (float)(e.played_percent / 100), 6},
                                  0xffffffffu, 3);
                    }
                    if (e.played) {
                        const float bw = gfx::text_width(T("Sett"), {gfx::SemiBold, 18}) + 24;
                        gfx::fill({r.x + r.w - 14 - bw, r.y + 14, bw, 30}, 0xa6000000u, 15);
                        gfx::text(r.x + r.w - 14 - bw / 2, r.y + 36, T("Sett"), {gfx::SemiBold, 18}, kText, 1);
                    }
                    const float ty = y + kEpH + 44;
                    char title[300];
                    std::snprintf(title, sizeof title, "%d. %s", e.index, e.name.c_str());
                    marquee_text(x, ty, title, {gfx::SemiBold, 22, kEpW}, focus ? kText : kText2, focus);
                    gfx::text(x, ty + 30, runtime_label(e.runtime_ticks), {gfx::Medium, 19}, kText3);
                    gfx::text(x, ty + 62, e.overview, {gfx::Regular, 19, kEpW, 3, 27}, kText3);
                }
        }
    }

    /* Extras: landscape cards, Cross plays. */
    if (!m_view.extras.empty()) {
        const float y = zone_top(Extras) - off;
        m_scroll[Extras].to(row_target(m_extra, (int)m_view.extras.size(), kSimW, kSimGap));
        if (m_scroll[Extras].step(dt, 12.f))
            m_animating = true;
        if (vis(y, kExtrasH)) {
            gfx::text(kPad, y + 30, T("Ekstramateriale"), {gfx::Bold, 30}, 0xebffffffu);
            for (int pass = 0; pass < 2; pass++)
                for (size_t i = 0; i < m_view.extras.size(); i++) {
                    const jf::Item &e = m_view.extras[i];
                    const bool focus = m_zone == Extras && (int)i == m_extra;
                    if ((pass == 0) == focus)
                        continue;
                    const float x = kPad + i * (kSimW + kSimGap) - m_scroll[Extras].value;
                    if (x > gfx::W + gfx::margin_x() || x + kSimW < -40 - gfx::margin_x())
                        continue;
                    const float lift = m_lifts.step("x" + e.id, focus, dt, &m_animating);
                    const float k = 1.f + 0.1f * lift, cy = y + 60;
                    const gfx::Rect r{x - kSimW * (k - 1) / 2, cy - kSimH * (k - 1) / 2, kSimW * k, kSimH * k};
                    if (lift > 0.01f)
                        gfx::shadow(r, 14 * k, 26, 0.3f * lift, 10 * lift);
                    /* Its own still, else the title's backdrop. */
                    const jf::Item &it = m_view.item;
                    if (!e.primary_tag.empty())
                        art::draw(r, m_client.image_url(e.id, "Primary", e.primary_tag, 640), e.primary_blurhash, 640,
                                  360, 14 * k);
                    else
                        art::draw(r, m_client.image_url(it.backdrop_owner, "Backdrop", it.backdrop_tag, 640),
                                  it.backdrop_blurhash, 640, 360, 14 * k);
                    marquee_text(x, cy + kSimH + 40, e.name, {gfx::SemiBold, 21, kSimW}, focus ? kText : kText2, focus);
                }
        }
    }

    /* Cast and crew: round portraits. */
    const std::vector<jf::Person> cast = cast_of(m_view.detail);
    if (!cast.empty()) {
        const float y = zone_top(Cast) - off;
        m_scroll[Cast].to(row_target(m_cast, (int)cast.size(), kCastD, kCastGap));
        if (m_scroll[Cast].step(dt, 12.f))
            m_animating = true;
        if (vis(y, kCastH)) {
            gfx::text(kPad, y + 30, T("Skuespillere og crew"), {gfx::Bold, 30}, 0xebffffffu);
            for (size_t i = 0; i < cast.size(); i++) {
                const jf::Person &p = cast[i];
                const float x = kPad + i * (kCastD + kCastGap) - m_scroll[Cast].value;
                if (x > gfx::W + gfx::margin_x() || x + kCastD < -40 - gfx::margin_x())
                    continue;
                const bool focus = m_zone == Cast && (int)i == m_cast;
                const float lift = m_lifts.step("cast" + p.id, focus, dt, &m_animating);
                const float k = 1.f + 0.1f * lift;
                const float d = kCastD * k;
                const gfx::Rect r{x - (d - kCastD) / 2, y + 56 - (d - kCastD) / 2, d, d};
                const std::string url =
                    p.image_tag.empty() ? std::string() : m_client.image_url(p.id, "Primary", p.image_tag, 340);
                if (url.empty()) {
                    gfx::fill(r, 0xff1a1a20u, d / 2);
                    gfx::text(r.x + d / 2, r.y + d / 2 + 16, first_letter(p.name), {gfx::Bold, 46}, kText3, 1);
                } else {
                    art::draw(r, url, p.blurhash, 340, 340, d / 2);
                }
                marquee_text(x + kCastD / 2, y + 56 + kCastD + 40, p.name, {gfx::SemiBold, 19, kCastD + 20},
                             focus ? kText : kText2, focus, 1);
                marquee_text(x + kCastD / 2, y + 56 + kCastD + 66, p.role.empty() ? p.type : p.role,
                             {gfx::Medium, 17, kCastD + 20}, kText3, focus, 1);
            }
        }
    }

    /* More like this: landscape cards that open their own page. */
    if (!m_view.similar.empty()) {
        const float y = zone_top(Similar) - off;
        m_scroll[Similar].to(row_target(m_similar, (int)m_view.similar.size(), kSimW, kSimGap));
        if (m_scroll[Similar].step(dt, 12.f))
            m_animating = true;
        if (vis(y, kSimilarH)) {
            gfx::text(kPad, y + 30, m_view.item.type == "BoxSet" ? T("I denne samlingen") : T("Mer som dette"),
                      {gfx::Bold, 30}, 0xebffffffu);
            for (int pass = 0; pass < 2; pass++)
                for (size_t i = 0; i < m_view.similar.size(); i++) {
                    const jf::Item &s = m_view.similar[i];
                    const bool focus = m_zone == Similar && (int)i == m_similar;
                    if ((pass == 0) == focus)
                        continue;
                    const float x = kPad + i * (kSimW + kSimGap) - m_scroll[Similar].value;
                    if (x > gfx::W + gfx::margin_x() || x + kSimW < -40 - gfx::margin_x())
                        continue;
                    const float lift = m_lifts.step("sim" + s.id, focus, dt, &m_animating);
                    const float k = 1.f + 0.1f * lift;
                    const gfx::Rect r{x - kSimW * (k - 1) / 2, y + 56 - kSimH * (k - 1) / 2, kSimW * k, kSimH * k};
                    if (lift > 0.01f)
                        gfx::shadow(r, 14 * k, 26, 0.3f * lift, 10 * lift);
                    art::draw(r, landscape_url(m_client, s, 640), landscape_blurhash(s), 640, 360, 14 * k);
                    if (lift > 0.01f)
                        marquee_text(r.x, r.y + r.h + 36, s.name, {gfx::SemiBold, 22, r.w}, alpha(kText, lift), focus);
                }
        }
    }
}

void Detail::draw(double now, float dt)
{
    m_now = now;
    m_animating = false;
    if (m_opened < 0)
        m_opened = now;
    m_enter.to(1.f);
    if (m_enter.step(dt, 14.f))
        m_animating = true;
    bool seerr_pending;
    {
        std::lock_guard<std::mutex> g(m_data->lock);
        m_view = m_data->c;
        m_seerr = m_data->seerr;
        m_have_seerr = m_data->have_seerr;
        seerr_pending = m_data->seerr_pending;
    }
    /* Seerr signed in after the page loaded (just after launch, say): look the
     * series up now, once, so its Options menu offers more seasons. */
    if (!m_have_seerr && !seerr_pending && !m_seerr_asked_late && m_view.item.type == "Series" &&
        !m_view.item.id.empty() && seerr_service::ready()) {
        m_seerr_asked_late = true;
        std::shared_ptr<Data> d = m_data;
        const jf::Item series = m_view.item;
        jelly5::spawn([d, series] { look_up_in_seerr(d, series); });
    }
    if (seerr_pending)
        m_animating = true;   /* the request button shows as soon as Seerr answers */
    seerr::RequestResult done;
    if (m_sheet.take_done(&done)) {   /* say how it went, and ask Seerr again (seasons moved) */
        m_note = request_note(done);
        m_note_dot = request_note_dot(done);
        m_note_at = now;
        std::shared_ptr<Data> d = m_data;
        const jf::Item series = m_view.item;
        jelly5::spawn([d, series] { look_up_in_seerr(d, series); });   /* no thread: the button stays as it was */
    }
    const jf::Item &it = m_view.item;

    /* Seasons: until the viewer moves the picker, follow the season and
     * episode to continue; episodes come from the page's own data. */
    if (!m_view.seasons.empty()) {
        if (!m_season_picked && m_view.have_target && m_view.target.id != m_followed &&
            !m_view.all_episodes.empty()) {
            /* Once per target (and again after a playback changes it). */
            for (size_t i = 0; i < m_view.seasons.size(); i++)
                if (m_view.seasons[i].id == m_view.target.season_id)
                    m_season = (int)i;
            season_moved();
            m_followed = m_view.target.id;
        } else {
            select_episodes();
        }
        m_episode = std::min(m_episode, std::max(0, (int)m_eps.size() - 1));
    }
    const std::vector<Zone> zs = zones();
    if (std::find(zs.begin(), zs.end(), m_zone) == zs.end())
        m_zone = Buttons;

    /* Page scroll: a section rises to y=160 when focused; the backdrop dims. */
    m_page.to(m_zone == Buttons ? 0.f : zone_top(m_zone) - 160);
    if (m_page.step(dt, 10.f))
        m_animating = true;

    /* PS VR2: the page as a room of its own: the backdrop far behind and all
     * round, the page's text a little out, the logo further. */
    const bool vr = gfx::vr_scene_begin();
    if (vr)
        gfx::vr_depth(-3.5f);
    const gfx::Rect full = vr ? gfx::Rect{-480, -270, 2880, 1620} : gfx::canvas();   /* (PS VR2: the room's art) */
    const bool dark_mode = draw_dark_mode_background(full);
    if (!dark_mode) {
        vr_room_glow(it.backdrop_blurhash, 1.f);
        gfx::fill(full, kBg);
        art::draw(full, m_client.image_url(it.backdrop_owner, "Backdrop", it.backdrop_tag, 1920), it.backdrop_blurhash,
                  1920, 1080, 0, 1.f, kBg);
    }
    if (vr) {   /* dimmed (more as the page scrolls), darker low down */
        if (!dark_mode && m_page.value > 1.f)   /* scrolled down: the art behind dims (one pass, darkened by the room too) */
            gfx::fill(full, alpha(kBg, std::min(0.3f, m_page.value / 1000.f)));
        gfx::vr_world();
        gfx::vr_depth(0.04f);
    } else if (!gfx::vr_world() && !dark_mode) {   /* PS VR2: the backdrop is the world behind; the page floats */
        gfx::fill_hgradient({0, 0, 576, gfx::H}, alpha(kBg, 0.92f), alpha(kBg, 0.72f));
        gfx::fill_hgradient({576, 0, 538, gfx::H}, alpha(kBg, 0.72f), alpha(kBg, 0.2f));
        gfx::fill_hgradient({1114, 0, 326, gfx::H}, alpha(kBg, 0.2f), alpha(kBg, 0.f));
        gfx::fill_vgradient({0, 486, gfx::W, 356}, alpha(kBg, 0.f), alpha(kBg, 0.85f));
        gfx::fill_vgradient({0, 842, gfx::W, 238}, alpha(kBg, 0.85f), kBg);
        gfx::fill(full, alpha(kBg, std::min(0.55f, m_page.value / 700.f)));
    }

    /* The text waits for the details (and the logo) so nothing is swapped in
     * front of the viewer; at most 0.6 s, then it fades in as one. */
    const std::string logo = m_client.image_url(it.logo_owner, "Logo", it.logo_tag, 900);
    const bool logo_ready = logo.empty() || art::get(logo, 900, 900) || art::failed(logo);
    if ((m_view.have_detail && logo_ready) || now - m_opened > 0.6)
        m_content.to(1.f);
    if (m_content.step(dt, 12.f) || m_content.target < 1.f)
        m_animating = true;
    gfx::push_opacity(m_content.value);
    draw_top(-m_page.value, dt);
    draw_sections(dt);
    gfx::pop_opacity();
    if (vr)
        gfx::vr_scene_end();   /* notes, the options and sheets on the canvas, in front */
    m_note_a.to(now - m_note_at < 4.0 ? 1.f : 0.f);
    if (m_note_a.step(dt, 10.f) || m_note_a.target > 0)
        m_animating = true;
    draw_note(m_note, m_note_a.value, m_note_dot);
    m_menu.draw(dt, &m_animating);
    m_sheet.draw(dt, &m_animating);
    if (art::animating())
        m_animating = true;
}

} // namespace ui
