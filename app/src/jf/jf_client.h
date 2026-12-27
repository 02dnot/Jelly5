/*
 * Jelly5 — Jellyfin for PS5
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The Jellyfin API as Jelly5 uses it: sign-in (password or Quick Connect),
 * the home rows, items, playback negotiation with the PS5 device profile and
 * playback reporting. Plain blocking calls; callers keep them off the render
 * thread. Builds on the console and on a development machine.
 *
 * Emby speaks the same API with other routes for the user's own items
 * (/Users/{id}/Items/...), its token as api_key, and without Quick Connect,
 * SyncPlay, MediaSegments, trickplay sheets, lyrics and BlurHash: a client is
 * made for one kind of server (Kind), and features() tells the screens what
 * that server has.
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

namespace jf {

constexpr int64_t kTicksPerSecond = 10000000;

struct Item {
    std::string id, name, type;               /* Movie, Series, Episode, ... */
    std::string sort_name;                    /* the server's SortName (library pages only) */
    std::string overview, official_rating;
    std::string video3d;                      /* Video3DFormat: HalfSideBySide, MVC ... (empty: 2D) */
    std::string series_id, series_name, season_id, season_name;
    int index = -1, parent_index = -1;        /* episode / season numbers */
    int year = 0;
    double community_rating = 0;
    int64_t runtime_ticks = 0;
    int64_t position_ticks = 0;               /* resume point */
    double played_percent = 0;
    bool played = false, favorite = false;
    int local_trailers = 0;                   /* trailer files next to the title */
    int unplayed = 0;                         /* a series' or season's episodes not yet watched */
    int special_features = 0;                 /* extras: behind the scenes, deleted scenes ... */
    std::vector<std::string> genres;

    /* Image owners and tags (an episode's logo/backdrop belong to its series). */
    std::string primary_tag, thumb_tag, logo_tag, backdrop_tag;
    std::string series_primary_tag;           /* an episode's series poster */
    std::string series_primary_blurhash;      /* ... and its BlurHash */
    std::string logo_owner, backdrop_owner, thumb_owner;
    std::string primary_blurhash, backdrop_blurhash, thumb_blurhash;
    std::string collection_type;              /* views: movies, tvshows, music ... */
    /* Music: a track's album and artist (the album's cover is its art). */
    std::string album_id, album, album_artist, album_artist_id;
    std::string album_primary_tag, album_blurhash;
    std::string premiere_date;                /* ISO date; a person's birth date */
    std::vector<std::string> locations;       /* a person's birthplace */
    std::string tmdb_id, tvdb_id;             /* ProviderIds (search and item ask for them) */
    std::string media_source_id;              /* Play: this version (chosen in Options); empty: the best */
    bool from_start = false;                  /* Play: from the beginning (no version's resume point either) */
    bool missing = false;                     /* LocationType Virtual: listed, but no file to play */

    /* Live TV. A channel (TvChannel): its number and, with AddCurrentProgram, what
     * is on now. A programme (Program): its channel, when it airs (Unix seconds,
     * UTC), what kind it is, and the recording set for it (TimerId: this one;
     * SeriesTimerId: every episode). Emby sends a flag only when it is true. */
    std::string channel_number, channel_id, channel_name, channel_primary_tag;
    std::string episode_title;
    int64_t start_utc = 0, end_utc = 0;
    bool is_live = false, is_new = false, is_premiere = false, is_repeat = false;
    bool is_movie = false, is_series = false, is_sports = false, is_kids = false, is_news = false;
    std::string timer_id, series_timer_id;
    std::string timer_status;                 /* a scheduled recording's: New, InProgress ... (timers()) */
    std::vector<Item> current_program;        /* a channel's programme on now (none or one) */
    const Item *now_on() const { return current_program.empty() ? nullptr : &current_program[0]; }

    /* A title from Seerr rather than this server (search, Discover): its TMDB
     * id, where it stands in Seerr (a seerr::Status), its art as absolute URLs
     * (through Seerr's image cache; empty when there is none to be had), and
     * the server's own item when it has the title. Empty for the server's items. */
    struct External {
        int tmdb_id = 0;
        int status = 0;                       /* Seerr's (also on a library item Discover shows) */
        int request = 0;                      /* "Mine forespørsler": the request's own state (seerr::RequestStatus) */
        int tmdb_ref = 0;                     /* a library item Discover shows: its TMDB id (not external) */
        std::string poster, backdrop, thumb;
        std::string jellyfin_id;
        bool unseen = false;                  /* Seerr names a server item this account didn't find */
    } ext;
    bool external() const { return ext.tmdb_id != 0; }
};

struct MediaStream {
    int index = -1;
    std::string type;                         /* Video, Audio, Subtitle */
    std::string codec, language, title, display_title, profile;
    std::string video_range, video_range_type;   /* Jellyfin's words (Emby's are translated): HDR; HDR10, DOVI ... */
    int width = 0, height = 0, channels = 0, bit_depth = 0;
    bool is_default = false, is_forced = false, is_external = false, is_text = false;
    bool is_hearing_impaired = false;         /* SDH (Jellyfin 10.9+, Emby) */
    std::string delivery_url;                 /* external subtitles */
    std::string delivery_method;              /* subtitles: Embed, External (also an embedded one in a transcode) ... */
};

struct Segment {
    std::string type;                         /* Intro, Outro, Recap, Preview, Commercial */
    double start = 0, end = 0;                /* seconds */
};

struct Chapter {
    double start = 0;                         /* seconds */
    std::string name;
    std::string image_tag;                    /* the server's chapter image, if it made one */
};

/* Scrubbing previews: sheets of tile_w x tile_h thumbnails, one every interval
 * (Emby's are single thumbnails: sheets of 1 x 1, found by their time). */
struct Trickplay {
    int width = 0, height = 0;                /* one thumbnail */
    int tile_w = 0, tile_h = 0, count = 0;
    double interval = 0;                      /* seconds between thumbnails */
    std::string url_base;                     /* + "<sheet>.jpg" + url_query; Emby: + its time in ticks */
    std::string url_query;
    int64_t sheet_ticks = 0;                  /* Emby: the ticks between sheets (0: Jellyfin's numbered sheets) */
    int64_t first_ticks = 0;                  /* Emby: the first sheet's time */
    bool valid() const { return width > 0 && height > 0 && tile_w > 0 && tile_h > 0 && count > 0 && interval > 0; }
};

/* What PlaybackInfo decided for one item. */
/* One version of a title (Jellyfin: a media source), as it would play. */
struct Version {
    std::string id, name;                     /* name: "4K", "1080p" ... (Jellyfin's) */
    std::string play_method, url;
    int height = 0;
    int64_t bitrate = 0;
    std::string label;                        /* "2160p · HEVC · HDR" */
    /* Embedded subtitles the server serves as files for this version (a transcode
     * carries none: DeliveryMethod External, IsExternal false). */
    std::vector<MediaStream> served_subtitles;
    std::vector<MediaStream> streams;         /* its own (another file: other indices) */
    int default_audio = -1, default_subtitle = -1;
};

struct Playback {
    std::string item_id, media_source_id, play_session_id;
    std::string play_method;                  /* DirectPlay, DirectStream, Transcode */
    std::string url;                          /* absolute, authorised */
    std::string container, transcode_reasons;
    int default_audio = -1, default_subtitle = -1;
    std::vector<MediaStream> streams;
    /* Every version, the chosen one (the best the PS5 plays, see playback_info) first. */
    std::vector<Version> versions;
    /* A Live TV channel: the stream the server opened for it (a tuner, an IPTV
     * connection). The reports carry it, and the stopped one closes it. */
    std::string live_stream_id;
    bool live = false;                        /* no end and no seeking (IsInfiniteStream) */
};

/* A recording the server will make (a timer). */
struct Timer {
    std::string id, program_id, series_timer_id;
    std::string status;                       /* New, InProgress, Completed, Cancelled, Error ... */
};

struct Person {
    std::string id, name, role, type;         /* type: Actor, Director, Writer ... */
    std::string image_tag, blurhash;
};

/* Everything the detail page shows beyond the row fields. */
struct Detail {
    std::vector<Person> people;
    std::vector<std::string> studios;
    std::string tagline;
    std::vector<MediaStream> streams;         /* the default source's, for badges */
    /* The title's versions when it has several (id, name, height, label; nothing about
     * how they would play: PlaybackInfo decides that). */
    std::vector<Version> versions;
};

/* The user's playback preferences, kept on the server (shared with every client). */
struct UserPrefs {
    std::string audio_language;               /* ISO 639-2, e.g. "nor"; empty = any */
    std::string subtitle_language;
    std::string subtitle_mode;                /* Default, Always, OnlyForced, None, Smart */
    bool autoplay_next = true;
    /* Read only (set_prefs leaves them as the server has them): "Remember audio/subtitle
     * selections", the next episodes start on the track chosen in the last (app/track_memory). */
    bool remember_audio = true;
    bool remember_subtitles = true;
};

struct PublicUser {
    std::string id, name, image_tag;
    bool has_password = true;
};

struct Page {
    std::vector<Item> items;
    int total = 0;
    bool ok = false;   /* the server answered (an empty library is ok, a failed request is not) */
};

/* A subtitle Jellyfin's subtitle plugins found for a title. */
struct RemoteSubtitle {
    std::string id, name, provider, language, format;
    int downloads = 0;
    bool hash_match = false, forced = false, hearing_impaired = false;
};

/* A line of a song's lyrics; start < 0 when the lyrics are not timed. */
struct LyricLine {
    double start = -1;                        /* seconds */
    std::string text;
    struct Cue {                              /* a word's timing (enhanced LRC), when the file has it */
        double start = 0;                     /* seconds */
        size_t from = 0, to = 0;              /* byte range in text */
    };
    std::vector<Cue> cues;
};

struct QuickConnect {
    std::string code, secret;
};

enum class Kind { Jellyfin, Emby };
/* "emby" / "jellyfin" (an account's kind in accounts.json); anything else is Jellyfin. */
const char *kind_key(Kind k);
Kind kind_of_key(const std::string &key);
/* What the server answers to /System/Info/Public: Jellyfin names itself in
 * ProductName ("Jellyfin Server"); Emby has none and a version 4.x.y.z. */
Kind kind_of_info(const std::string &product_name, const std::string &version);

/* The addresses to try for one the viewer typed, most likely first. With a scheme it
 * is only itself; without one, a domain name tries https first (a server reached
 * from outside, behind a proxy), a local address Jellyfin's http port first. */
std::vector<std::string> server_candidates(std::string typed);

/* Unix seconds (UTC) from the servers' dates ("2026-10-08T22:15:00.0000000Z"), 0 for
 * none, and back as a query value ("2026-10-08T22:15:00Z"). */
int64_t utc_of(const std::string &iso);
std::string iso_of(int64_t utc);

/* What a kind of server offers beyond the shared API (the screens ask these,
 * never the kind). */
struct Features {
    bool quick_connect = true;
    bool syncplay = true;                     /* "Se sammen" */
    bool lyrics = true;
    bool home_sections = true;                /* the web client's home order (DisplayPreferences) */
    bool latin_sort_names = true;             /* SortName in Latin letters: Jellyfin's are, Emby's keep their script */
    bool media_segments = true;               /* recaps, previews, commercials too (Emby marks only intros and credits) */
    /* A title's versions are items of their own (a media source's id is an item's): each with
     * its own resume point (Jellyfin 12), runtime and segments. Emby's are not. */
    bool version_items = true;
};

class Client {
public:
    Client(std::string server, std::string device_id, std::string device_name);

    const std::string &server() const { return server_; }
    const std::string &device_id() const { return device_id_; }
    const std::string &device_name() const { return device_name_; }
    void set_server(std::string server);
    /* The kind of server; set with the server, before anyone uses the client. */
    Kind kind() const { return kind_; }
    void set_kind(Kind k) { kind_ = k; }
    Features features() const;
    /* The query parameter that carries the token in a URL: ApiKey (Jellyfin) or api_key (Emby). */
    const char *token_param() const { return kind_ == Kind::Emby ? "api_key" : "ApiKey"; }
    const std::string &user_image_tag() const { return user_image_tag_; }
    const std::string &token() const { return token_; }
    const std::string &user_id() const { return user_id_; }
    const std::string &user_name() const { return user_name_; }
    void set_session(std::string token, std::string user_id, std::string user_name);
    void note_image_tag(std::string tag) { user_image_tag_ = std::move(tag); }
    bool signed_in() const { return !token_.empty(); }
    /* Safe from any thread: requests may run in parallel. */
    std::string last_error() const { std::lock_guard<std::mutex> g(error_lock_); return error_; }

    /* Server name, version, Id and kind from /System/Info/Public; false if unreachable. */
    /* timeout_s: 0 is the usual request timeout. */
    bool public_info(std::string *name, std::string *version, std::string *id = nullptr, Kind *kind = nullptr,
                     int timeout_s = 0);

    bool authenticate(const std::string &user, const std::string &password);
    bool quick_connect_start(QuickConnect *out);
    /* true once the code was approved (and the session is set). */
    bool quick_connect_poll(const QuickConnect &qc, bool *approved);
    /* Approves another app's Quick Connect code for this session's user, as
     * the phone does (Seerr signs in this way: app/seerr_service). */
    bool quick_connect_authorize(const std::string &code);
    /* The token still works (GET /Users/Me). */
    bool validate();
    std::vector<PublicUser> public_users();
    bool get_prefs(UserPrefs *out);
    bool set_prefs(const UserPrefs &p);

    /* raw (optional): the server's answer as it came, for the saved home screen (items_of). */
    std::vector<Item> resume(int limit, const std::string &parent_id = std::string(), std::string *raw = nullptr);
    std::vector<Item> next_up(int limit, const std::string &series_id = std::string(), std::string *raw = nullptr);
    std::vector<Item> views(std::string *raw = nullptr);
    /* Random movies and series that have both a logo and a backdrop (the hero). */
    std::vector<Item> featured(int limit, std::string *raw = nullptr);
    /* The same from a response saved earlier (the hero is cached between launches). */
    std::vector<Item> featured_from(const std::string &raw, int limit);
    std::vector<Item> latest(const std::string &parent_id, int limit, std::string *raw = nullptr);
    /* "Nylig lagt til" past what latest() gives (/Items/Latest has no pages): a
     * library's titles newest first, from `start`. collection_type is the
     * library's ("movies", "tvshows", ...); series go by their newest episode. */
    Page latest_page(const std::string &parent_id, const std::string &collection_type, int start, int limit);
    std::vector<Item> episodes(const std::string &series_id, const std::string &season_id);
    /* A library page: types e.g. "Movie" or "Series"; sort_by e.g. "DateCreated,SortName". */
    /* filter: extra query, e.g. "&AlbumArtistIds=<id>" (an artist's albums). */
    Page library(const std::string &parent_id, const std::string &types, const std::string &sort_by,
                 bool descending, int start, int limit, const std::string &filter = std::string());
    /* A music library's album artists (Jellyfin's "Album Artists"), paged like library(). */
    Page album_artists(const std::string &parent_id, const std::string &sort_by, bool descending, int start,
                       int limit);
    /* The genres in one library (for its filter). */
    std::vector<std::string> genres_in(const std::string &parent_id, const std::string &types);
    /* How many titles of a library (with its filter) sort before `letter` by name:
     * the index of the first one from that letter on (A-Å jumps). -1 on failure. */
    int count_before(const std::string &parent_id, const std::string &types, const std::string &filter,
                     const std::string &letter);
    static std::string escape(const std::string &s);   /* for a query value */
    /* A cheap request that needs no sign-in: is the server there? */
    bool ping();
    /* This client's requests in a row that got no answer at all: the server or
     * the network is gone. 0 once anything answers. */
    int unreachable_streak() const { return unreachable_.load(); }
    /* The home screen's sections as the user ordered them in Jellyfin (Settings ->
     * Home: "resume", "nextup", "latestmedia", "smalllibrarytiles", "none" ...),
     * empty when they kept the default. *ok (if given) is false when the server did not answer. */
    std::vector<std::string> home_sections(bool *ok = nullptr);
    /* The user's display settings for libraries (from /Users/Me): ids of libraries
     * left out of "Nylig lagt til". */
    const std::vector<std::string> &latest_excludes() const { return latest_excludes_; }
    /* A playlist's entries, in its order. */
    std::vector<Item> playlist_items(const std::string &playlist_id);
    /* A song's lyrics (Jellyfin's .lrc / lyric plugins); empty when it has none. */
    std::vector<LyricLine> lyrics(const std::string &item_id);
    /* types e.g. "Movie,Series" or "Person" (Jellyfin's own matching and order). */
    std::vector<Item> search(const std::string &term, const std::string &types, int limit);

    /* Jellyfin's recommendations: "because you watched X" and the like. */
    struct Recommendation {
        std::string type;                     /* SimilarToRecentlyPlayed, HasActorFromRecentlyPlayed, ... */
        std::string baseline;                 /* the title or person it is built on */
        std::vector<Item> items;
    };
    std::vector<Recommendation> recommendations(int categories, int items);
    /* Genre names in the library (movies and series). */
    std::vector<std::string> genres();
    /* Titles in a genre, in random order. */
    std::vector<Item> genre_items(const std::string &genre, int limit);
    /* A title's extras: behind the scenes, deleted scenes, featurettes. */
    std::vector<Item> special_features(const std::string &id);
    /* A title's theme songs (an episode's or season's come from its series). */
    std::vector<Item> theme_songs(const std::string &id);
    bool item(const std::string &id, Item *out, Detail *detail = nullptr);
    std::vector<Item> seasons(const std::string &series_id);
    std::vector<Item> similar(const std::string &id, int limit);
    /* What a person is in, in this library: types e.g. "Movie" or "Series", newest first. */
    std::vector<Item> person_items(const std::string &person_id, const std::string &types, int limit);
    bool set_favorite(const std::string &id, bool favorite);
    bool set_played(const std::string &id, bool played);
    /* A title's own trailer files (YouTube trailers are not played: not Jellyfin's). */
    std::vector<Item> local_trailers(const std::string &id);
    /* Drops the resume point: the title leaves "Fortsett å se". */
    bool clear_position(const std::string &id);
    /* Min liste: the user's favourite movies, series and collections, newest first. */
    std::vector<Item> favorites(int limit, std::string *raw = nullptr);
    /* A folder's or collection's direct children, e.g. sort_by "PremiereDate,SortName". */
    std::vector<Item> children(const std::string &parent_id, const std::string &sort_by, int limit);
    std::vector<Segment> segments(const std::string &item_id);
    /* Emby: an item's (JSON, with Chapters) intro and credits markers as segments. */
    static std::vector<Segment> emby_markers_of(const std::string &item_json);
    /* Chapters and trickplay of what plays (media_source_id picks the version). */
    bool media_extras(const std::string &item_id, const std::string &media_source_id, std::vector<Chapter> *chapters,
                      Trickplay *trickplay);

    /* audio_index < 0: the server's default track; subtitle_index -2: the
     * server's default, -1: none. */
    /* max_bitrate (bits/s, 0 = no cap): above it the server transcodes down. */
    /* media_source_id: that version only (the server applies the indices to the version
     * it names, and to none without one); empty: every version, the indices not sent.
     * channel: a Live TV channel (its server transcode is asked for short segments).
     * prefer: every version, but this one plays (first in versions) when the server has it. */
    bool playback_info(const std::string &item_id, int64_t start_ticks, int audio_index,
                       int subtitle_index, Playback *out, int64_t max_bitrate = 0,
                       const std::string &media_source_id = std::string(), bool channel = false,
                       const std::string &prefer = std::string());
    std::string image_url(const std::string &owner, const char *type, const std::string &tag,
                          int width) const;
    /* Subtitle auto-sync (evo_subsync): what it reads from the server instead of the
     * film's file. sync_audio_url: one audio track of a version, as 16 kHz mono PCM
     * (WAV), to which the caller appends "&startTimeTicks=N" per window; empty when
     * the server cannot give that track alone. subtitle_file_url: an embedded text
     * track as the server cuts it out (SRT); empty for any other. Both authorised
     * (never log them). container_index: a stream's index in the file itself. */
    std::string sync_audio_url(const std::string &item_id, const Version &v, const MediaStream &audio) const;
    std::string subtitle_file_url(const std::string &item_id, const Version &v, const MediaStream &sub) const;
    static int container_index(const Version &v, const MediaStream &s);
    /* + "&playSessionId=<one window's>": a DELETE that ends the server's encoder for
     * an audio window (/Videos/ActiveEncodings); authorised, never log it. */
    std::string sync_stop_url() const;

    void report_start(const Playback &pb, int64_t position_ticks);
    /* audio_index, subtitle_index: the server's stream indices (as playback_info's;
     * -1 audio and -2 subtitle: not known, not sent; subtitle -1: off). */
    void report_progress(const Playback &pb, int64_t position_ticks, bool paused, int audio_index = -1,
                         int subtitle_index = -2);
    void report_stopped(const Playback &pb, int64_t position_ticks);
    /* Ends a server transcode (no-op for direct play). */
    void stop_encoding(const Playback &pb);

    /* The PS5 device profile (JSON) sent with PlaybackInfo. */
    /* segment_s > 0: the length of a transcode's HLS segments (else the server's own). */
    static std::string device_profile_json(int64_t max_bitrate = 0, int segment_s = 0);

    /* "Authorization: MediaBrowser ..." with this session's token (also for the websocket). */
    std::string auth_header() const;
    /* The remote-control websocket: Jellyfin's /socket, Emby's /embywebsocket (which
     * takes the token in the URL too). Carries the token: never logged. */
    std::string socket_url() const;
    /* Remote control: this device plays video and audio and takes playstate
     * commands and messages (POST /Sessions/Capabilities/Full). */
    bool post_capabilities();
    /* Ends this session on the server: its token stops working (signing out,
     * an account removed from the console). */
    bool logout();
    /* Subtitle search through the server's plugins (Open Subtitles and the like):
     * the user may manage subtitles (an administrator, or the policy allows it)
     * and, as far as an administrator can see, a subtitle plugin is installed.
     * Checked by check_subtitle_search() after sign-in. */
    bool can_search_subtitles() const { return subtitle_search_; }
    void check_subtitle_search();
    std::vector<RemoteSubtitle> search_subtitles(const std::string &item_id, const std::string &language);
    /* The server downloads it next to the video (a new external subtitle stream). */
    bool download_subtitle(const std::string &item_id, const std::string &subtitle_id);

    /* Jellyfin's Instant Mix: songs like this one (or album, artist, genre). */
    std::vector<Item> instant_mix(const std::string &id, int limit);

    /* Live TV. The user may watch it and the server has channels (an M3U or
     * HDHomeRun tuner, set up in its dashboard; Emby needs Premiere for it). */
    /* *answered (if given): the server said so either way (false: it could not be asked). */
    bool live_tv_available(bool *answered = nullptr);
    /* The user's channels in the server's order, favourites first; with what is on now. */
    Page channels(int start, int limit, bool with_current_program, bool favorites_only = false);
    /* The guide: programmes of these channels that air between from and to (Unix
     * seconds), by start time. */
    /* false when a request failed (*out then holds what did come). */
    bool programs(const std::vector<std::string> &channel_ids, int64_t from, int64_t to, std::vector<Item> *out);
    /* One programme, fresh (its recording state after a change). */
    bool program(const std::string &id, Item *out);
    /* Recordings made by the server's DVR, newest first. */
    std::vector<Item> recordings(int limit);
    /* Recordings set for later (or under way): each as its programme, with its
     * timer (timer_id, timer_status). */
    std::vector<Item> timers();
    /* Records a programme, or (series) every episode of its series on that channel:
     * the server's defaults for it (padding, keep) as they are. */
    bool record(const std::string &program_id, bool series);
    bool cancel_timer(const std::string &timer_id);
    bool cancel_series_timer(const std::string &series_timer_id);
    /* The user may set and cancel recordings (Policy EnableLiveTvManagement). */
    bool can_record() const { return can_record_; }
    /* Ends a live stream the server opened for this device (also when it never played). */
    void close_live_stream(const Playback &pb);

    /* A GET / POST of the API, for modules with their own endpoints (app/syncplay). */
    bool get_json(const std::string &path, std::string *body, int timeout_s = 0);
    bool post_json(const std::string &path, const std::string &json, std::string *body);

    /* Items from a list answer (one the client fetched before: the saved home screen). */
    std::vector<Item> items_of(const std::string &body);

private:
    bool emby() const { return kind_ == Kind::Emby; }
    /* The signed-in user (Jellyfin's /Users/Me, Emby's /Users/{id}), and one of
     * their items with its query begun: "&fields=..." follows (Jellyfin:
     * /Items/{id}?userId=, Emby: /Users/{id}/Items/{id}?UserId=). */
    std::string me_path() const;
    void emby_thumbnails(const std::string &item_id, Trickplay *tp);
    std::vector<Segment> emby_markers(const std::string &item_id);
    std::string user_item_path(const std::string &id) const;

    Kind kind_ = Kind::Jellyfin;
    std::string server_, device_id_, device_name_;
    std::string token_, user_id_, user_name_, user_image_tag_;
    bool is_admin_ = false, manages_subtitles_ = false, subtitle_search_ = false;
    bool can_record_ = false, live_tv_access_ = false;
    std::vector<std::string> latest_excludes_;
    bool hide_played_in_latest_ = true;   /* the user's "hide played in latest" (validate) */
    /* Never throws: a mutex's first lock takes memory from the system, and when that
     * is refused lock() throws, which nobody catches on a worker thread. A failed
     * request must not end the app; its message is dropped instead. The constructor
     * calls this once, so the first lock happens at sign-in, not at the first failure. */
    void set_error(std::string e) noexcept
    {
        try {
            std::lock_guard<std::mutex> g(error_lock_);
            error_ = std::move(e);
        } catch (const std::system_error &) {
        }
    }
    std::string error_;
    mutable std::mutex error_lock_;
    std::atomic<int> unreachable_{0};   /* see unreachable_streak */
};

} // namespace jf
