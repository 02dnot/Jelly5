/*
 * Nuvio PS5
 * Copyright (C) 2026 Husam Osman
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/*
 * The Nuvio Player's frame loop.
 *
 * One playback: parse the page's request, show Nuvio's loading screen while
 * the stream opens on a worker thread, then every frame
 *
 *   input -> interface commands -> status -> timers
 *   GPU clear, video quad, subtitles layer, interface layer, present
 *
 * presenting only when something on screen changed. The page gets progress
 * every five seconds and the final result (position, what to do next, the
 * tracks chosen) before it reopens.
 */
#include "nuvio_player.h"
#include "app/i18n.h"
#include "app/settings.h"
#include "app/perf.h"
#include "jelly5_bitstream.h"

#include "nuvio_bridge.h"
#include "nuvio_control.h"
#include "nuvio_input.h"
#include "nuvio_osd.h"
#include "gfx/gfx.h"
#include "ui/player_ui.h"
#include "nuvio_session.h"
#include "nuvio_subs.h"
#include "ui_canvas.h"
#include "ui_image.h"
#include "ui_text.h"

#include "evo/Application.hpp"
#include "evo/services/PlaybackController.hpp"

#include "evo_agc_runtime.h"
#include "evo_boot_log.h"
#include "evo_boot_trace.h"
#include "evo_playback.h"
#include "evo_stream_io.h"
#include "evo_subsync.h"
#include "evo_thread.h"
#include "evo_vdec.h"
#include "pp_playback.h"
#include "jelly5_vr.h"

#include "cJSON.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <new>
#include <pthread.h>
#include <string>
#include <strings.h>
#include <unistd.h>
#include <vector>
#include <mutex>

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/dovi_meta.h>
#include <libavutil/pixdesc.h>

extern pp_playback g_pp_pb;
extern char nuvio_stream_headers[4096];
extern char nuvio_stream_user_agent[512];
extern "C" int nuvio_stream_live;   /* evo_stream_io: a live channel's open options */
/* Which EVO screen is up. The engine's decode, audio and subtitle threads
 * park unless it is the player (2): EVO's screen manager set it on entering
 * its player screen, and nothing else does. */
extern int screen;
extern AVFormatContext *play_fmt;
extern int video_stream_index;
extern int audio_stream_index;
extern volatile int pb_prebuffer_hold;
extern int pb_prebuffer_packets;
int evo_demux_seek_busy(void);
void evo_demux_rebuffer(int64_t target_us, int max_ms);
float evo_demux_prebuffer_progress(void);
double evo_demux_buffered_s(void);
void evo_demux_set_net_readahead_s(int seconds);
extern volatile int evo_demux_state;
extern volatile unsigned long packet_queue_ring_fallbacks;
extern int dbg_video_packets;
extern int g_vdec_force_ffmpeg;
extern char nuvio_vdec_conf[512];
extern volatile unsigned nuvio_control_beats;
extern volatile int nuvio_control_stage;
extern int dbg_video_frames;
void evo_log_alloc_state(const char *when);
}

namespace evo {
extern int DisplayWidth;
extern int DisplayHeight;
}

namespace {

constexpr int kScreenNone = 0;
constexpr int kScreenPlayer = 2;
constexpr int CW = 1920, CH = 1080;     /* overlay canvases */

evo::PlaybackController *s_pb = nullptr;
int s_user_id = -1;
ui_canvas s_osd_canvas, s_sub_canvas;
/* Jelly5: the GPU interface (src/ui/player_ui) in place of Nuvio's canvas one. */
ui::PlayerUi s_osd;

/* Jelly5: headless (music behind the menus) - nothing drawn, no controller; the
 * status and request are published for the app to draw. */
std::atomic<bool> s_headless{false};
/* Jelly5: the caller's own stop (a theme song's, the music's): the run ends when it
 * is set, and does not start when it already is. Null for a film. */
std::atomic<const std::atomic<bool> *> s_stop{nullptr};
std::mutex s_now_lock;
NuvioStatus s_now_status;
NuvioRequest s_now_request;
bool s_now_active = false;
unsigned s_now_track = 0;

/* The viewer's language preferences for the audio pick (set per playback). */
std::vector<std::string> s_audio_langs;
/* Jelly5: the audio track the viewer chose earlier in this series (the container's
 * stream, for the request's first source; -1 none). Cleared when the viewer picks
 * another or another source opens. Read on the open thread. */
std::atomic<int> s_keep_audio{-1};

double now_s()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ---- names for the quality line and track lists ----------------------------------- */

std::string video_codec_name(enum AVCodecID id)
{
    switch (id) {
    case AV_CODEC_ID_HEVC: return "HEVC";
    case AV_CODEC_ID_H264: return "H.264";
    case AV_CODEC_ID_AV1: return "AV1";
    case AV_CODEC_ID_VP9: return "VP9";
    case AV_CODEC_ID_VP8: return "VP8";
    case AV_CODEC_ID_MPEG2VIDEO: return "MPEG-2";
    case AV_CODEC_ID_MPEG4: return "MPEG-4";
    case AV_CODEC_ID_VC1: return "VC-1";
    default: return avcodec_get_name(id);
    }
}

std::string audio_codec_name(const AVCodecParameters *par)
{
    switch (par->codec_id) {
    case AV_CODEC_ID_TRUEHD: return "TrueHD";
    case AV_CODEC_ID_MLP: return "MLP";
    case AV_CODEC_ID_DTS:
        if (par->profile == AV_PROFILE_DTS_HD_MA) return "DTS-HD MA";
        if (par->profile == AV_PROFILE_DTS_HD_HRA) return "DTS-HD HRA";
        if (par->profile == AV_PROFILE_DTS_EXPRESS) return "DTS Express";
        return "DTS";
    case AV_CODEC_ID_EAC3:
        return par->profile == AV_PROFILE_EAC3_DDP_ATMOS ? "Dolby Digital+ Atmos" : "Dolby Digital+";
    case AV_CODEC_ID_AC3: return "Dolby Digital";
    case AV_CODEC_ID_AAC: return "AAC";
    case AV_CODEC_ID_FLAC: return "FLAC";
    case AV_CODEC_ID_OPUS: return "Opus";
    case AV_CODEC_ID_VORBIS: return "Vorbis";
    case AV_CODEC_ID_MP3: return "MP3";
    case AV_CODEC_ID_ALAC: return "ALAC";
    default:
        if (par->codec_id >= AV_CODEC_ID_PCM_S16LE && par->codec_id < AV_CODEC_ID_ADPCM_IMA_QT)
            return "PCM";
        return avcodec_get_name(par->codec_id);
    }
}

std::string channel_name(int ch)
{
    switch (ch) {
    case 1: return "Mono";
    case 2: return "Stereo";
    case 3: return "2.1";
    case 6: return "5.1";
    case 7: return "6.1";
    case 8: return "7.1";
    default: return ch > 0 ? std::to_string(ch) + " ch" : std::string();
    }
}

/* How good an audio stream is, for the default pick. */
int audio_rank(const AVStream *st)
{
    const AVCodecParameters *p = st->codecpar;
    int r = 0;
    switch (p->codec_id) {
    case AV_CODEC_ID_TRUEHD: case AV_CODEC_ID_MLP: r = 90; break;
    case AV_CODEC_ID_FLAC: case AV_CODEC_ID_ALAC: r = 85; break;
    case AV_CODEC_ID_DTS: r = p->profile == AV_PROFILE_DTS_HD_MA ? 88 : 60; break;
    case AV_CODEC_ID_EAC3: r = 55; break;
    case AV_CODEC_ID_AC3: r = 45; break;
    case AV_CODEC_ID_OPUS: r = 40; break;
    case AV_CODEC_ID_AAC: r = 35; break;
    default:
        r = (p->codec_id >= AV_CODEC_ID_PCM_S16LE && p->codec_id < AV_CODEC_ID_ADPCM_IMA_QT) ? 86 : 20;
    }
    return r * 10 + std::min(8, p->ch_layout.nb_channels);
}

bool is_commentary(const AVStream *st)
{
    if (st->disposition & (AV_DISPOSITION_COMMENT | AV_DISPOSITION_VISUAL_IMPAIRED))
        return true;
    const AVDictionaryEntry *t = av_dict_get(st->metadata, "title", nullptr, 0);
    return t && t->value && (strcasestr(t->value, "commentary") || strcasestr(t->value, "description"));
}

std::string stream_lang(const AVStream *st)
{
    const AVDictionaryEntry *l = av_dict_get(st->metadata, "language", nullptr, 0);
    return l && l->value ? l->value : "";
}

} // namespace

/*
 * PlaybackController asks this when a file opens (NUVIO_APP hook): the first
 * stream in the viewer's preferred languages, and within the language the
 * best one (lossless before lossy, more channels first), never commentary.
 */
extern "C" int nuvio_pick_audio_stream(AVFormatContext *fmt, int current)
{
    if (!fmt)
        return -1;
    auto decodable = [&](unsigned i) {
        const AVStream *st = fmt->streams[i];
        return st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && avcodec_find_decoder(st->codecpar->codec_id);
    };
    const int keep = s_keep_audio;   /* Jelly5: the series' remembered track first */
    if (keep >= 0 && keep < (int)fmt->nb_streams && decodable((unsigned)keep))
        return keep;
    auto best_in = [&](const std::string &key) {
        int best = -1, best_rank = -1;
        for (unsigned i = 0; i < fmt->nb_streams; i++) {
            if (!decodable(i) || is_commentary(fmt->streams[i]))
                continue;
            if (!key.empty() && nuvio_language_key(stream_lang(fmt->streams[i])) != key)
                continue;
            int rank = audio_rank(fmt->streams[i]);
            if (fmt->streams[i]->disposition & AV_DISPOSITION_DEFAULT)
                rank += 1;
            if (rank > best_rank) {
                best_rank = rank;
                best = (int)i;
            }
        }
        return best;
    };
    for (const std::string &lang : s_audio_langs) {
        const int pick = best_in(nuvio_language_key(lang));
        if (pick >= 0)
            return pick;
    }
    /* No preference matched: the best track in the file's own default language. */
    if (current >= 0 && current < (int)fmt->nb_streams) {
        const int pick = best_in(nuvio_language_key(stream_lang(fmt->streams[current])));
        if (pick >= 0)
            return pick;
    }
    return current;
}

namespace {

/* ---- background work -------------------------------------------------------------- */

struct OpenJob {
    pthread_t thread{};
    std::atomic<bool> running{false};
    std::atomic<bool> done{false};
    bool ok = false;
    int kind = 0;                 /* 0 open, 1 audio switch */
    evo::PlaybackSource src;
    double at = 0;
    int audio_stream = -1;
};

void *open_thread(void *arg)
{
    OpenJob *j = static_cast<OpenJob *>(arg);
    if (j->kind == 1)
        j->ok = s_pb->switchAudioTrack(j->audio_stream);
    else
        j->ok = s_pb->startPlaybackSource(j->src, j->at);
    j->done = true;
    return nullptr;
}

bool start_job(OpenJob &j)
{
    j.done = false;
    j.ok = false;
    j.running = true;
    if (evo_thread_create(&j.thread, open_thread, &j) != 0) {
        j.running = false;
        return false;
    }
    return true;
}

void finish_job(OpenJob &j)
{
    if (j.running) {
        pthread_join(j.thread, nullptr);
        j.running = false;
    }
}

/* Addon subtitles: asks each Stremio subtitle URL the page computed and adds
 * what comes back (preferred languages first). Runs beside the playback. */
struct SubFetch {
    std::vector<NuvioRequest::SubtitleRequest> requests;
    std::vector<std::string> langs;
    int session = 0;
};
std::atomic<int> s_session{0};

std::string fetch_text(const std::string &url, int timeout_s)
{
    AVIOContext *io = nullptr;
    AVDictionary *o = nullptr;
    std::string out;
    av_dict_set(&o, "rw_timeout", std::to_string(timeout_s * 1000000).c_str(), 0);
    av_dict_set(&o, "user_agent", "Mozilla/5.0 (PlayStation 5) NuvioPS5", 0);
    if (avio_open2(&io, url.c_str(), AVIO_FLAG_READ, nullptr, &o) >= 0) {
        unsigned char buf[16384];
        int n;
        while ((n = avio_read(io, buf, sizeof buf)) > 0 && out.size() < 4 * 1024 * 1024)
            out.append((const char *)buf, (size_t)n);
        avio_closep(&io);
    }
    av_dict_free(&o);
    return out;
}

void *subtitle_fetch_thread(void *arg)
{
    SubFetch *f = static_cast<SubFetch *>(arg);
    struct Found { std::string url, lang, label, headers; int pref; };
    std::vector<Found> found;
    for (const auto &q : f->requests) {
        if (s_session != f->session)
            break;
        const std::string body = fetch_text(q.url, 12);
        cJSON *root = cJSON_Parse(body.c_str());
        const cJSON *arr = cJSON_GetObjectItem(root, "subtitles");
        const cJSON *it;
        int n = 0;
        cJSON_ArrayForEach(it, arr) {
            const char *url = cJSON_GetStringValue(cJSON_GetObjectItem(it, "url"));
            const char *lang = cJSON_GetStringValue(cJSON_GetObjectItem(it, "lang"));
            if (!url || !*url)
                continue;
            Found x;
            x.url = url;
            x.lang = lang ? lang : "";
            x.label = q.addon;
            const cJSON *h = cJSON_GetObjectItem(it, "headers");
            if (!h) {
                const cJSON *bh = cJSON_GetObjectItem(it, "behaviorHints");
                h = cJSON_GetObjectItem(cJSON_GetObjectItem(bh, "proxyHeaders"), "request");
            }
            if (h)
                x.headers = nuvio_headers_from_json(h, nullptr);
            x.pref = 1000;
            for (size_t k = 0; k < f->langs.size(); k++)
                if (nuvio_language_key(x.lang) == nuvio_language_key(f->langs[k]))
                    x.pref = (int)k;
            found.push_back(x);
            n++;
        }
        cJSON_Delete(root);
        evo_bt("subs: addon '%s' gave %d", q.addon.c_str(), n);
    }
    std::stable_sort(found.begin(), found.end(), [](const Found &a, const Found &b) { return a.pref < b.pref; });
    int added = 0;
    for (const Found &x : found) {
        if (s_session != f->session || added >= 40)
            break;
        nuvio_subs_add_external(x.url.c_str(), x.lang.c_str(), x.label.c_str(), x.headers.c_str());
        added++;
    }
    delete f;
    return nullptr;
}

/* ---- per-playback state ------------------------------------------------------------ */

struct Session {
    NuvioRequest req;
    NuvioResult res;
    OpenJob job;
    bool opened = false;          /* the stream is open (job finished ok) */
    bool started = false;         /* a frame is on screen */
    bool failed = false;
    std::string error;
    bool cancel = false;
    bool done = false;
    bool user_picked_subs = false;
    bool keep_subs_pending = false;   /* Jelly5: the series' remembered subtitle is still to be found */
    /* The selected subtitle track, found again once a reopened stream is open:
     * an external one by its url, an embedded one by its stream index. */
    bool resub_pending = false;
    std::string resub_url;
    int resub_stream = -1;
    double open_started = 0;
    double last_frame_at = 0;
    double last_pos = 0, last_pos_change = 0;
    double wd_since = 0;              /* hardware decoder watchdog */
    int wd_frames = -1;
    int wd_consumed = 0;
    long long wd_keys = 0;            /* keyframes handed over when the watch began */
        double vq_empty_since = 0;        /* underrun watch */
    int rebuffers = 0;
    double last_rebuffer_at = -1e9;
    int drop_retries = 0;             /* the stream broke off early: reopen attempts so far */
    double retry_at = 0, drop_pos = 0, playing_since = 0;
    int64_t last_pts = INT64_MIN;
    NuvioStatus st;
    std::vector<int> audio_streams;   /* status.audio index -> stream */
    int sync_track = -1;              /* subtitle auto-sync: the track it runs (or ran) on */
    bool sync_external = false;       /* ... an external one (only those take a rate) */
    std::string sync_result;
    /* Auto-sync's rate belongs to the external file it was found for (by URL, as
     * resub_url): another track on screen runs at 1.0 (sync_scale_follow). */
    std::string scale_url;
    double scale_value = 1.0;
    int scale_sel = -2;               /* the track the rate was last set for */
};

void update_hdr(bool playing)
{
    static int s_want = 0;
    static bool s_refused = false;
    const int trc = evo_agc_runtime_last_video_trc();
    const int want = (playing && !jelly5_vr_active() && (trc == 16 || trc == 18)) ? 1 : 0;   /* the headset is SDR */
    if (!playing)
        s_refused = false;
    if (want == s_want || (want && s_refused))
        return;
    evo_bt("nuvio: hdr10 %s (trc=%d)", want ? "on" : "off", trc);
    if (evo_agc_runtime_set_hdr_output(want) == 0)
        s_want = want;
    else if (want)
        s_refused = true;   /* the display said no: stay tone-mapped */
}

/* Dolby Vision profile of a stream, 0 when it carries none. */
int dolby_vision_profile(const AVCodecParameters *p)
{
    for (int i = 0; i < p->nb_coded_side_data; i++)
        if (p->coded_side_data[i].type == AV_PKT_DATA_DOVI_CONF &&
            p->coded_side_data[i].size >= sizeof(AVDOVIDecoderConfigurationRecord))
            return ((const AVDOVIDecoderConfigurationRecord *)p->coded_side_data[i].data)->dv_profile;
    return 0;
}

std::string quality_line()
{
    if (!play_fmt)
        return "";
    const char *dot = "  \xC2\xB7  ";
    std::string q;
    if (video_stream_index >= 0 && video_stream_index < (int)play_fmt->nb_streams) {
        const AVCodecParameters *p = play_fmt->streams[video_stream_index]->codecpar;
        /* Width too: a scope film is 3840x1600 or 1920x800, still 4K or 1080p. */
        const int w = p->width, h = p->height;
        if (w >= 3200 || h >= 2000) q = "4K";
        else if (w >= 2400 || h >= 1400) q = "1440p";
        else if (w >= 1800 || h >= 1000) q = "1080p";
        else if (w >= 1200 || h >= 700) q = "720p";
        else if (h > 0) q = std::to_string(h) + "p";
        /* The PS5 cannot output Dolby Vision: profile 8 shows its HDR10/HLG
         * base layer, and profile 5 is rebuilt into HDR10 (src/dv_rpu.c) when
         * this build has that pipeline - which is what the label says. */
        const int dv = dolby_vision_profile(p);
        const char *hdr = p->color_trc == AVCOL_TRC_SMPTE2084 ? (dv ? "HDR10 (Dolby Vision)" : "HDR10")
                          : p->color_trc == AVCOL_TRC_ARIB_STD_B67 ? (dv ? "HLG (Dolby Vision)" : "HLG")
                          : dv == 5 ? (evo_agc_runtime_pipeline_valid(EVO_AGC_PIPE_VIDEO_DV5)
                                           ? "HDR10 (Dolby Vision)" : "Dolby Vision 5")
                          : nullptr;
        if (hdr)
            q += std::string(q.empty() ? "" : dot) + hdr;
        q += std::string(q.empty() ? "" : dot) + video_codec_name(p->codec_id);
    }
    if (audio_stream_index >= 0 && audio_stream_index < (int)play_fmt->nb_streams) {
        const AVCodecParameters *p = play_fmt->streams[audio_stream_index]->codecpar;
        q += std::string(q.empty() ? "" : dot) + audio_codec_name(p);
        const std::string ch = channel_name(p->ch_layout.nb_channels);
        if (!ch.empty())
            q += " " + ch;
    }
    return q;
}

/* What the upscaler did to the last frame (evo_agc_upscale_label), in the viewer's words. */
std::string upscale_name(const char *label)
{
    const std::string l = label ? label : "Off";
    if (l == "Sharp")
        return T("Skarp (FSR 1)");
    if (l.rfind("AI", 0) == 0)   /* the network: Standard, Large (a PS5 Pro), Maximum */
        return std::string(T("AI (Anime4K)")) + (l == "AI (Large)" ? " L" : l == "AI (Maximum)" ? " UL" : "");
    if (l == "Off (HDR source)")
        return T("Av (HDR-video)");
    if (l == "Off (source >= output)")
        return T("Av (videoen er like skarp som skjermen)");
    if (l == "Off (unavailable)")
        return T("Av (ikke tilgjengelig)");
    return T("Av");
}

/* The L3 panel (Jellyfin's "Playback Info", for this player): what is playing,
 * how it is decoded and output, and how the stream is keeping up. */
std::vector<std::pair<std::string, std::string>> playback_stats(const Session &s)
{
    std::vector<std::pair<std::string, std::string>> v;
    if (!play_fmt)
        return v;
    char b[256];
    v.push_back({std::string("#") + T("Strøm"), ""});
    std::string fmt = play_fmt->iformat && play_fmt->iformat->name ? play_fmt->iformat->name : "?";
    fmt = fmt.substr(0, fmt.find(','));
    if (play_fmt->bit_rate > 0) {
        std::snprintf(b, sizeof b, "  \xC2\xB7  %.1f Mbps", play_fmt->bit_rate / 1e6);
        fmt += b;
    }
    v.push_back({T("Beholder"), fmt});
    std::snprintf(b, sizeof b, T("%.0f s fremover"), std::max(0.0, s.st.buffered - s.st.position));
    v.push_back({T("Buffer"), b});
    int vq = 0, aq = 0, ab = 0;
    evo_pb_queue_depth(&vq, &aq, &ab);
    std::snprintf(b, sizeof b, T("video %d  \xC2\xB7  lyd %d pakker"), vq, aq);
    v.push_back({T("Køer"), b});
    v.push_back({T("Rebuffringer"), std::to_string(s.rebuffers)});

    if (video_stream_index >= 0 && video_stream_index < (int)play_fmt->nb_streams) {
        const AVStream *vs = play_fmt->streams[video_stream_index];
        const AVCodecParameters *p = vs->codecpar;
        v.push_back({std::string("#") + T("Video"), ""});
        std::string codec = video_codec_name(p->codec_id);
        if (const char *prof = avcodec_profile_name(p->codec_id, p->profile))
            codec += std::string(" ") + prof;
        const double fps = vs->avg_frame_rate.den ? av_q2d(vs->avg_frame_rate) : evo_pb_video_fps();
        std::snprintf(b, sizeof b, "%s  \xC2\xB7  %d\xC3\x97%d  \xC2\xB7  %.3g fps", codec.c_str(), p->width, p->height, fps);
        v.push_back({T("Video"), b});
        const AVPixFmtDescriptor *pd = av_pix_fmt_desc_get((AVPixelFormat)p->format);
        const int dv = dolby_vision_profile(p);
        const char *range = p->color_trc == AVCOL_TRC_SMPTE2084 ? "HDR10" : p->color_trc == AVCOL_TRC_ARIB_STD_B67 ? "HLG" : "SDR";
        std::snprintf(b, sizeof b, "%s%s  \xC2\xB7  %d-bit  \xC2\xB7  %s", range, dv ? (" + Dolby Vision " + std::to_string(dv)).c_str() : "",
                      pd ? pd->comp[0].depth : 8, av_color_primaries_name(p->color_primaries) ? av_color_primaries_name(p->color_primaries) : "?");
        v.push_back({T("Fargeområde"), b});
        v.push_back({T("Dekoder"), evo_pb_active_backend() == EVO_VDEC_BACKEND_NATIVE ? T("Maskinvare (sceVideodec2)")
                                                                                     : T("Programvare (FFmpeg)")});
        int w = 0, h = 0;
        evo_agc_runtime_get_size(&w, &h);
        std::snprintf(b, sizeof b, "%d\xC3\x97%d  \xC2\xB7  %s", w, h, evo_agc_runtime_hdr_output_active() ? "HDR10" : "SDR");
        v.push_back({T("Skjerm"), b});
        v.push_back({T("Oppskalering"), upscale_name(evo_agc_upscale_label())});
    }
    if (audio_stream_index >= 0 && audio_stream_index < (int)play_fmt->nb_streams) {
        const AVCodecParameters *p = play_fmt->streams[audio_stream_index]->codecpar;
        v.push_back({std::string("#") + T("Lyd"), ""});
        std::string a = audio_codec_name(p);
        const std::string ch = channel_name(p->ch_layout.nb_channels);
        if (!ch.empty())
            a += " " + ch;
        std::snprintf(b, sizeof b, "  \xC2\xB7  %d kHz", p->sample_rate / 1000);
        a += b;
        if (p->bit_rate > 0) {
            std::snprintf(b, sizeof b, "  \xC2\xB7  %lld kbps", (long long)(p->bit_rate / 1000));
            a += b;
        }
        v.push_back({T("Lyd"), a});
        if (jelly5_bs_active())   /* the TV or receiver decodes it */
            std::snprintf(b, sizeof b, T("HDMI-bitstr\xC3\xB8m (%s)"), jelly5_bs_name());
        else
            std::snprintf(b, sizeof b, T("PCM, %d kanaler"), p->ch_layout.nb_channels);
        v.push_back({T("Utgang"), b});
    }
    return v;
}

void refresh_audio(Session &s)
{
    s.st.audio.clear();
    s.audio_streams.clear();
    s.st.audio_active = -1;
    for (const auto &t : s_pb->getAudioTracks()) {
        NuvioAudioTrack a;
        a.stream = t.streamIndex;
        a.lang = (t.language == "UND" || t.language == "und") ? "" : t.language;
        a.title = t.title;
        if (play_fmt && t.streamIndex >= 0 && t.streamIndex < (int)play_fmt->nb_streams) {
            const AVStream *st = play_fmt->streams[t.streamIndex];
            a.codec = audio_codec_name(st->codecpar);
            a.is_default = (st->disposition & AV_DISPOSITION_DEFAULT) != 0;
        } else {
            a.codec = t.codecName;
        }
        a.channels = channel_name(t.channels);
        if (t.streamIndex == s_pb->getActiveAudioStream())
            s.st.audio_active = (int)s.st.audio.size();
        s.st.audio.push_back(a);
        s.audio_streams.push_back(t.streamIndex);
    }
}

/* The position, pause and tracks for the app's progress reports (once a second). */
void report_progress(const Session &s)
{
    const int audio = s.st.audio_active >= 0 && s.st.audio_active < (int)s.st.audio.size()
                          ? s.st.audio[s.st.audio_active].stream
                          : -1;
    /* Asking "Ser du fortsatt på?" at an episode's end: the server sees a pause. */
    const bool paused = s.st.paused || s_osd.post_play_active();
    nuvio_control_report(s.req.id.c_str(), s.st.position, s.st.duration, paused ? 1 : 0, audio,
                         nuvio_subs_selected());
}

/* The viewer's subtitle preference: their language, else a forced track in
 * the audio's language when subtitles are off. Re-run as addon tracks arrive
 * until the viewer picks one themselves. */
void auto_select_subtitles(Session &s)
{
    if (s.user_picked_subs || nuvio_subs_selected() >= 0)
        return;
    const NuvioPrefs &p = s.req.prefs;
    const int n = nuvio_subs_count();
    /* Jelly5: the subtitle the viewer chose earlier in this series (or off) is their
     * choice here too. A file still loading is waited for; one that failed, or a
     * track that is not there, leaves it to the rules below. */
    if (s.keep_subs_pending) {
        if (p.keep_subtitle == 1) {
            s.keep_subs_pending = false;
            s.user_picked_subs = true;
            return;
        }
        int found = -1, external = 0;
        nuvio_sub_track t{};
        for (int i = 0; i < n && found < 0; i++) {
            if (nuvio_subs_track(i, &t) != 0)
                continue;
            if (p.keep_subtitle == 2 && t.external && external++ == p.keep_subtitle_at)
                found = i;
            else if (p.keep_subtitle == 3 && !t.external && t.stream == p.keep_subtitle_at)
                found = i;
        }
        if (found >= 0 && t.state == 0)
            return;   /* still loading: nothing else meanwhile */
        s.keep_subs_pending = false;
        if (found >= 0 && t.state == 1) {
            s.user_picked_subs = true;
            nuvio_subs_select(found);
            s_osd.note_subtitle_choice();
            return;
        }
    }
    auto find = [&](const std::string &lang, bool forced_only) {
        const std::string key = nuvio_language_key(lang);
        int best = -1, best_score = -1;
        for (int i = 0; i < n; i++) {
            nuvio_sub_track t;
            if (nuvio_subs_track(i, &t) != 0 || t.state != 1)
                continue;
            if (nuvio_language_key(t.lang) != key || forced_only != (t.forced != 0))
                continue;
            const int score = (t.external ? 0 : 20) + (t.hearing_impaired ? 0 : 5) +
                              (t.is_default ? 2 : 0) + (t.bitmap ? 0 : 1);
            if (score > best_score) {
                best_score = score;
                best = i;
            }
        }
        return best;
    };
    int pick = -1;
    if (p.subtitles_enabled) {
        for (const std::string &l : p.subtitle_langs)
            if ((pick = find(l, false)) >= 0)
                break;
    } else if (p.forced_only_when_off && s.st.audio_active >= 0) {
        pick = find(s.st.audio[s.st.audio_active].lang, true);
    }
    /* Jelly5: nothing by the rule - the server's own pick by its user's settings, once
     * every subtitle file is in (one still loading may be the language asked for). */
    if (pick < 0 && p.server_subtitle != 0) {
        int external = 0, found = -1;
        bool loading = false;
        for (int i = 0; i < n; i++) {
            nuvio_sub_track t{};
            if (nuvio_subs_track(i, &t) != 0)
                continue;
            loading = loading || (t.external && t.state == 0);
            if (p.server_subtitle == 2 && t.external && external++ == p.server_subtitle_at && t.state == 1)
                found = i;
            else if (p.server_subtitle == 3 && !t.external && t.stream == p.server_subtitle_at && t.state == 1)
                found = i;
        }
        if (!loading)
            pick = found;
    }
    if (pick >= 0) {
        nuvio_subs_select(pick);
        s_osd.note_subtitle_choice();
    }
}

float video_pixel_aspect()
{
    if (!play_fmt || video_stream_index < 0 || video_stream_index >= (int)play_fmt->nb_streams)
        return 1.0f;
    AVStream *stream = play_fmt->streams[video_stream_index];
    AVRational sar = av_guess_sample_aspect_ratio(play_fmt, stream, nullptr);
    if (sar.num <= 0 || sar.den <= 0)
        sar = stream->codecpar->sample_aspect_ratio;
    if (sar.num <= 0 || sar.den <= 0)
        return 1.0f;
    const float ratio = (float)sar.num / (float)sar.den;
    return std::isfinite(ratio) && ratio > 0.0f ? ratio : 1.0f;
}

nuvio_rect video_rect(const pp_video_frame &f)
{
    nuvio_rect r = {0, 0, (float)CW, (float)CH};
    float dw = (float)(f.disp_w ? f.disp_w : 16) * video_pixel_aspect();
    float dh = (float)(f.disp_h ? f.disp_h : 9);
    const int mode = (int)s_pb->getViewMode();
    if (mode == 2)
        return r;
    const float sx = CW / dw, sy = CH / dh;
    const float k = mode == 1 ? std::max(sx, sy) : std::min(sx, sy);
    r.w = dw * k;
    r.h = dh * k;
    r.x = (CW - r.w) * 0.5f;
    r.y = (CH - r.h) * 0.5f;
    return r;
}

/* The request's subtitle files for the source that plays. One tied to a source (a
 * transcode's embedded track served as a file) comes only with that source: another
 * version has its own tracks, timed for it. */
void add_request_subtitles(const NuvioRequest &req, const std::string &source_id)
{
    for (const NuvioSubtitleRef &r : req.subtitles)
        if (r.source.empty() || r.source == source_id)
            nuvio_subs_add_external(r.url.c_str(), r.lang.c_str(), r.label.c_str(), r.headers.c_str());
}

/* The id of the source the request plays now. */
std::string playing_source(const NuvioRequest &req)
{
    return req.source_index >= 0 && req.source_index < (int)req.sources.size() ? req.sources[req.source_index].id
                                                                                : std::string();
}

/* Before a reopen: the subtitles start over, keeping what the viewer had - the
 * request's files for the source that opens (add_request_subtitles, in the
 * request's order, which the progress reports count on), then the external tracks
 * an addon or a search added, the delay, and which track was on (found again by
 * restore_subtitles; an embedded one only when the same file opens again). Indices
 * change: embedded tracks come after the externals once the stream is open. */
void sync_cancel(Session &s);

static void reset_subtitles(Session &s, bool same_file, const std::string &source_id)
{
    sync_cancel(s);   /* the tracks are made anew: a run's result would land on another */
    std::vector<NuvioSubtitleRef> ext;
    const int sel = nuvio_subs_selected(), n = nuvio_subs_count();
    if (!s.resub_pending) {   /* not still waiting from a reopen that never opened */
        s.resub_url.clear();
        s.resub_stream = -1;
    }
    for (int i = 0; i < n; i++) {
        nuvio_sub_track t;
        char *url = nullptr, *headers = nullptr;
        int stream = -1;
        if (nuvio_subs_track(i, &t) == 0 && nuvio_subs_track_source(i, &url, &headers, &stream) == 0) {
            if (url)
                ext.push_back({url, t.lang, t.title, headers ? headers : ""});
            if (i == sel && !s.resub_pending) {
                if (url)
                    s.resub_url = url;
                else if (same_file)
                    s.resub_stream = stream;
            }
        }
        std::free(url);
        std::free(headers);
    }
    if (!same_file)
        s.resub_stream = -1;   /* another file: its stream indices are other tracks */
    s.resub_pending = !s.resub_url.empty() || s.resub_stream >= 0;
    const int delay = nuvio_subs_delay_ms();
    nuvio_subs_close();   /* (the rate back to 1.0: sync_scale_follow sets it again) */
    nuvio_subs_set_delay_ms(delay);
    s.scale_sel = -2;
    if (!same_file)
        s.scale_url.clear();   /* another file: other timing */
    add_request_subtitles(s.req, source_id);
    for (const NuvioSubtitleRef &r : ext) {
        bool requested = false;   /* the request's own: added above, or another version's */
        for (const NuvioSubtitleRef &q : s.req.subtitles)
            requested = requested || q.url == r.url;
        if (!requested)
            nuvio_subs_add_external(r.url.c_str(), r.lang.c_str(), r.label.c_str(), r.headers.c_str());
    }
}

/* After a reopen: the track that was on, on again. */
static void restore_subtitles(Session &s)
{
    if (!s.resub_pending)
        return;
    s.resub_pending = false;
    const int n = nuvio_subs_count();
    for (int i = 0; i < n; i++) {
        char *url = nullptr, *headers = nullptr;
        int stream = -1;
        if (nuvio_subs_track_source(i, &url, &headers, &stream) != 0)
            continue;
        const bool same = url ? s.resub_url == url : s.resub_stream >= 0 && s.resub_stream == stream;
        std::free(url);
        std::free(headers);
        if (same) {
            nuvio_subs_select(i);
            s_osd.note_subtitle_choice();
            return;
        }
    }
}

/* Open source `index` of the request at `at` seconds, on the worker thread. */
void open_source(Session &s, int index, double at)
{
    const NuvioSource src = s.req.sources[index];
    reset_subtitles(s, false, src.id);
    s.req.url = src.url;
    s.req.headers = src.headers;
    s.req.user_agent = src.user_agent;
    s.req.source_index = index;
    s.req.stream_title = src.title;
    s.req.stream_description = src.description;
    s.req.stream_addon = src.addon;
    s.req.start_position = at;
    std::snprintf(nuvio_stream_headers, sizeof nuvio_stream_headers, "%s", src.headers.c_str());
    std::snprintf(nuvio_stream_user_agent, sizeof nuvio_stream_user_agent, "%s", src.user_agent.c_str());
    s.opened = s.started = s.failed = false;
    s.error.clear();
    s.last_pts = INT64_MIN;
    s.user_picked_subs = false;
    s.keep_subs_pending = false;   /* the remembered tracks were found in the first source's file */
    s_keep_audio = -1;
    /* The new file's tracks are picked anew: only the viewer's subtitle file comes
     * back (reset_subtitles), so only that stays their choice. */
    s.res.audio_picked = false;
    s.res.subtitle_picked = s.res.subtitle_picked && !s.resub_url.empty();
    s.job.kind = 0;
    s.job.src = evo::PlaybackSource();
    s.job.src.url = src.url;
    s.job.src.title = s.req.header_title();
    s.job.src.provider = "nuvio";
    s.job.at = at;
    s.open_started = now_s();
    s_osd.begin(&s.req, s.open_started);
    start_job(s.job);
    evo_bt("nuvio: opening source %d at %.1f s", index, at);
}

/* Subtitle auto-sync listens to the film's dialogue: on direct play only (a transcode's
 * timeline is the server's, a live channel has none), for a text track. The audio
 * comes from the server alone (jf::Client::sync_audio_url, a few MB a window), an
 * embedded track's cues as the server's file of it. The film's own file is read
 * instead only when it is small (<= 10 Mbit/s): a 4K remux would be gigabytes. */
struct SyncPlan {
    std::string audio_url, cue_url;
    bool file_ok = false;   /* the file itself may be read (also when the server's audio fails) */
};

bool sync_plan(const Session &s, SyncPlan *plan)
{
    const std::string &u = s.job.src.url;
    if (!s.started || u.find("static=true") == std::string::npos || u.find("liveStreamId=") != std::string::npos ||
        evo_stream_io_url_is_playlist(u.c_str()) || !evo_subsync_path_supported(u.c_str()))
        return false;
    nuvio_sub_track t;
    const int sel = nuvio_subs_selected();
    if (sel < 0 || nuvio_subs_track(sel, &t) != 0 || t.bitmap || t.state != 1 || (!t.external && t.stream < 0))
        return false;
    const NuvioSource *src = s.req.source_index >= 0 && s.req.source_index < (int)s.req.sources.size()
                                 ? &s.req.sources[s.req.source_index]
                                 : nullptr;
    plan->file_ok = play_fmt && play_fmt->bit_rate > 0 && play_fmt->bit_rate <= 10000000;
    if (src) {
        const auto a = src->sync_audio.find(s_pb->getActiveAudioStream());
        const auto c = t.external ? src->sync_subtitles.end() : src->sync_subtitles.find(t.stream);
        if (a != src->sync_audio.end() && (t.external || c != src->sync_subtitles.end())) {
            plan->audio_url = a->second;
            if (!t.external)
                plan->cue_url = c->second;
        }
    }
    return !plan->audio_url.empty() || plan->file_ok;
}

bool sync_possible(const Session &s)
{
    SyncPlan plan;
    return sync_plan(s, &plan);
}

void sync_cancel(Session &s)
{
    if (evo_subsync_running())
        evo_subsync_cancel();
    s.sync_track = -1;
    s.sync_result.clear();
}

void sync_start(Session &s)
{
    if (evo_subsync_running()) {   /* a second press stops it */
        sync_cancel(s);
        return;
    }
    SyncPlan plan;
    if (!sync_plan(s, &plan))
        return;
    const int sel = nuvio_subs_selected();
    nuvio_sub_track t;
    if (nuvio_subs_track(sel, &t) != 0)
        return;
    evo_subsync_set_request_headers(s.req.headers.c_str(), s.req.user_agent.c_str());
    evo_subsync_set_server_source(plan.audio_url.c_str(), plan.cue_url.c_str(), s.req.sync_stop_url.c_str(),
                                  s_pb->getDurationSeconds(), plan.file_ok ? 1 : 0);
    const int audio = s_pb->getActiveAudioStream();
    int ok = 0;
    if (t.external) {
        double *cs = nullptr, *ce = nullptr;
        const int n = nuvio_subs_cues(sel, &cs, &ce);
        ok = n > 0 && evo_subsync_start(s.job.src.url.c_str(), audio, -1, cs, ce, n);
        std::free(cs);
        std::free(ce);
    } else {
        ok = evo_subsync_start(s.job.src.url.c_str(), audio, t.stream, nullptr, nullptr, 0);
    }
    s.sync_track = sel;
    s.sync_external = t.external != 0;
    s.sync_result = ok ? std::string() : std::string(T("Kunne ikke starte"));
    evo_bt("subsync: %s for subtitle track %d (%s, audio %s)", ok ? "started" : "not started", sel,
           t.external ? "external" : "embedded", plan.audio_url.empty() ? "from the file" : "from the server");
}

/* A finished run: its delay (and rate) for the track it ran on, if that is still on.
 * The row in Tilpass undertekster keeps a short outcome; a toast says it in full. */
void sync_poll(Session &s, double now)
{
    evo_subsync_result_t r;
    if (!evo_subsync_take_result(&r))
        return;
    evo_bt("subsync: status %d, %+.2f s, scale %.5f, %d windows", r.status, r.delay_s, r.scale, r.windows_used);
    char b[160];
    /* An embedded track is offset only (its rate is the film's; render stretches
     * only external ones): a rate found for one is no trustworthy answer. */
    if (r.status == EVO_SUBSYNC_OK && !s.sync_external && std::fabs(r.scale - 1.0) > 1e-6)
        r.status = EVO_SUBSYNC_LOW_CONF;
    if (r.status == EVO_SUBSYNC_OK && s.sync_track == nuvio_subs_selected()) {
        nuvio_subs_set_delay_ms((int)std::lround(r.delay_s * 1000.0));
        if (s.sync_external) {
            char *url = nullptr, *headers = nullptr;
            int stream = -1;
            if (nuvio_subs_track_source(s.sync_track, &url, &headers, &stream) == 0 && url) {
                s.scale_url = url;
                s.scale_value = r.scale;
                s.scale_sel = -2;   /* set now, by sync_scale_follow */
            }
            std::free(url);
            std::free(headers);
        }
        const char *ratio = evo_subsync_ratio_label(r.scale);   /* "25->23.976 fps" */
        std::snprintf(b, sizeof b, "%+.1f s%s%s", r.delay_s, ratio ? "  \xC2\xB7  " : "", ratio ? ratio : "");
        s.sync_result = b;
        std::snprintf(b, sizeof b, T("Undertekstene er synkronisert (%+.1f s)"), r.delay_s);
        s_osd.toast(b, now);
    } else if (r.status == EVO_SUBSYNC_LOW_CONF) {
        s.sync_result = T("Ingen sikker match");
        s_osd.toast(T("Fant ingen sikker match \xE2\x80\x93 juster forsinkelsen selv"), now);
    } else if (r.status == EVO_SUBSYNC_ERROR) {
        s.sync_result = T("Kunne ikke lese lyden");
        s_osd.toast(s.sync_result, now);
    } else {
        s.sync_result.clear();   /* stopped, or another track since: nothing to apply */
    }
}

/* The rate auto-sync found applies to its own external file only: each time the
 * track on screen changes (or the tracks were made anew), 1.0 unless it is that one. */
void sync_scale_follow(Session &s)
{
    const int sel = nuvio_subs_selected();
    if (sel == s.scale_sel)
        return;
    s.scale_sel = sel;
    double scale = 1.0;
    if (sel >= 0 && !s.scale_url.empty()) {
        char *url = nullptr, *headers = nullptr;
        int stream = -1;
        if (nuvio_subs_track_source(sel, &url, &headers, &stream) == 0 && url && s.scale_url == url)
            scale = s.scale_value;
        std::free(url);
        std::free(headers);
    }
    nuvio_subs_set_scale(scale);
}

void apply(Session &s, const OsdCommand &c)
{
    switch (c.cmd) {
    case OsdCmd::TogglePause:
        s_pb->togglePause();
        break;
    case OsdCmd::SeekTo:
        if (!s.req.live)   /* a live channel airs where it airs */
            s_pb->seekTo(std::max(0.0, c.value));
        break;
    case OsdCmd::Stop:
        s.done = true;
        if (s.res.state.empty())
            s.res.state = s.failed ? "error" : "stopped";
        break;
    case OsdCmd::PlayNext:
        s.done = true;
        /* "ended" only when the title played to its end (the end detector set it);
         * a skip (R1, Next, a phone's Next) is not an end: repeat-one replays an
         * ended track, a skipped one moves on. */
        if (s.res.state != "ended")
            s.res.state = "stopped";
        s.res.action = "next";
        s.res.season = s.req.next.season;
        s.res.episode = s.req.next.episode;
        s.res.video_id = s.req.next.video_id;
        break;
    case OsdCmd::PlayEpisode:
        s.done = true;
        s.res.state = "stopped";
        s.res.action = "episode";
        s.res.season = c.season;
        s.res.episode = c.episode;
        s.res.video_id = c.video_id;
        break;
    case OsdCmd::SelectAudio:
        if (c.index >= 0 && c.index < (int)s.audio_streams.size() && !s.job.running) {
            s.job.kind = 1;
            s.job.audio_stream = s.audio_streams[c.index];
            s.res.audio_picked = true;
            s_keep_audio = -1;
            s.st.switching = true;
            start_job(s.job);
        }
        break;
    case OsdCmd::SelectSubtitle:
        if (c.index != s.sync_track)
            sync_cancel(s);   /* it ran for the other track */
        s.user_picked_subs = true;
        s.keep_subs_pending = false;
        s.res.subtitle_picked = true;
        nuvio_subs_select(c.index);
        break;
    case OsdCmd::SubtitleDelay:
        nuvio_subs_set_delay_ms((int)c.value);
        break;
    case OsdCmd::SubtitleStyle:
        break;
    case OsdCmd::SetViewMode:
        s_pb->setViewMode((evo::ViewMode)c.index);
        break;
    case OsdCmd::SubtitleAutoSync:
        sync_start(s);
        break;
    case OsdCmd::SwitchSource:
        if (c.index >= 0 && c.index < (int)s.req.sources.size() && !s.job.running) {
            const double at = s.started ? s_pb->getPositionSeconds() : s.req.start_position;
            s_pb->stopPlayback();
            open_source(s, c.index, at);
            nuvio_bridge_source(c.index);
        }
        break;
    }
}

} // namespace

/* ---- public -------------------------------------------------------------------------- */

extern "C" void nuvio_player_set_headless(int headless) { s_headless = headless != 0; }
void nuvio_player_set_stop(const std::atomic<bool> *stop) { s_stop = stop; }
bool nuvio_player_stop_requested(void)
{
    const std::atomic<bool> *stop = s_stop;
    return stop && *stop;
}

static bool s_left_in_player;   /* music: the last run kept player mode on */

extern "C" void nuvio_player_leave(void)
{
    if (!s_left_in_player)
        return;
    s_left_in_player = false;
    update_hdr(false);
    evo_agc_runtime_set_player_mode(0);
}

bool nuvio_player_now_playing(NuvioStatus *st, NuvioRequest *req, unsigned *track)
{
    std::lock_guard<std::mutex> g(s_now_lock);
    if (!s_now_active)
        return false;
    if (st)
        *st = s_now_status;
    if (req)
        *req = s_now_request;
    if (track)
        *track = s_now_track;
    return true;
}

extern "C" void nuvio_player_init(int user_id)
{
    s_user_id = user_id;
    s_pb = new evo::PlaybackController();
    evo::Application::getInstance().setPlaybackController(s_pb);
    avformat_network_init();
    pp_playback_init(&g_pp_pb);
    pp_playback_set_output(&g_pp_pb, evo::DisplayWidth, evo::DisplayHeight, PP_ASPECT_FIT);
    evo_vdec_prefer_nv12(1);
    if (ui_canvas_init(&s_osd_canvas, CW, CH) != 0 || ui_canvas_init(&s_sub_canvas, CW, CH) != 0)
        evo_bt("nuvio: overlay canvases could not be allocated");
    if (ui_text_init() != 0)
        evo_bt("nuvio: fonts failed");
    if (nuvio_subs_init() != 0)
        evo_bt("nuvio: libass failed");
    evo_bt("nuvio: player ready (%dx%d)", evo::DisplayWidth, evo::DisplayHeight);
}

/*
 * The hardware decoder is taking the stream but returning no pictures (or
 * gave up): reopen the same source at the same point on the software decoder.
 * One-way for this playback - g_vdec_force_ffmpeg stays set until the next
 * request - so a seek cannot land back on the decoder that failed.
 */
static void reopen_at(Session &s, double at)
{
    s_pb->stopPlayback();
    reset_subtitles(s, true, playing_source(s.req));
    s.req.start_position = at;
    s.opened = s.started = s.failed = false;
    s.error.clear();
    s.last_pts = INT64_MIN;
    s.job.kind = 0;
    s.job.src = evo::PlaybackSource();
    s.job.src.url = s.req.url;
    s.job.src.title = s.req.header_title();
    s.job.src.provider = "nuvio";
    s.job.at = at;
    s.open_started = now_s();
    s.wd_frames = -1;
    s_osd.begin(&s.req, s.open_started, true);
    start_job(s.job);
}

static void reopen_software(Session &s, const char *why)
{
    const double at = s.started ? s_pb->getPositionSeconds() : s.req.start_position;
    evo_bt("nuvio: hardware decoder %s - reopening at %.1f s on the software decoder", why, at);
    g_vdec_force_ffmpeg = 1;
    reopen_at(s, at);
}

/* The stream broke off well before the end - the network or the server went
 * away: try again from where it stopped, waiting a little longer each time;
 * after six tries, say so. Without this a dropped connection looked like the
 * end of the episode and played the next. */
/* Live HLS (a channel the server transcodes or remuxes) arrives a segment at a time,
 * in real time: on a cushion shorter than a segment the player runs dry before each
 * next one and stalls every few seconds (Jellyfin's default 3 s segments did, every
 * 3.1 s). Channels ask for 1 s segments (jf::Client::playback_info), so 3 s held
 * rides over the gaps. No more than that: the video queue holds about 4 s of a 25 fps
 * channel, and a cushion it cannot reach parks the player until the server, asked
 * for nothing, drops the stream (2026-10-08: 6 s after a stall did just that). A raw
 * live TS trickles in: 2 s is enough. */
static int64_t live_cushion_us(const Session &s)
{
    return evo_stream_io_url_is_playlist(s.req.url.c_str()) ? 3000000 : 2000000;
}

static bool connection_dropped(Session &s, double now, bool keep_pos = false)
{
    if (s.drop_retries >= 6) {
        s.failed = true;
        s.error = s.req.str("connection_gone", "The connection to the server was lost.");
        return true;
    }
    s.drop_retries++;
    if (!keep_pos)   /* live: joined again where it airs now */
        s.drop_pos = s.req.live ? 0.0 : std::max(0.0, s.st.position - 2.0);
    s.retry_at = now + std::min(10.0, 1.5 * s.drop_retries);
    evo_bt("nuvio: stream broke off at %.1f s - retry %d", s.drop_pos, s.drop_retries);
    s_pb->stopPlayback();
    s.opened = false;
    s_osd.toast(s.req.str("connection_lost", "Lost the connection - trying again\xE2\x80\xA6"), now);
    return true;
}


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

extern "C" void nuvio_player_run(const char *json)
{
    const std::atomic<bool> *const stop = s_stop;
    if (stop && *stop)
        return;   /* stopped before it opened */
    static Session s_storage;
    Session &s = s_storage;
    s.~Session();
    new (&s) Session();
    if (!nuvio_request_parse(json, s.req)) {
        evo_bt("nuvio: unusable play request");
        return;
    }
    g_vdec_force_ffmpeg = 0;      /* each playback starts on the hardware decoder */
    {
        /* Decoder test overrides (LAN debug builds of the payload serve them). */
        char *conf = nullptr;
        nuvio_vdec_conf[0] = 0;
        if (nuvio_bridge_get("/api/debug/vdec-conf", &conf) == 200 && conf)
            std::snprintf(nuvio_vdec_conf, sizeof nuvio_vdec_conf, "%s", conf);
        free(conf);
    }
        const int session = ++s_session;
    s_audio_langs = s.req.prefs.audio_langs;
    s_keep_audio = s.req.source_index == 0 ? s.req.prefs.keep_audio_stream : -1;
    s.keep_subs_pending = s.req.source_index == 0 && s.req.prefs.keep_subtitle != 0;
    std::snprintf(nuvio_stream_headers, sizeof nuvio_stream_headers, "%s", s.req.headers.c_str());
    nuvio_stream_live = s.req.live ? 1 : 0;
    std::snprintf(nuvio_stream_user_agent, sizeof nuvio_stream_user_agent, "%s", s.req.user_agent.c_str());

    const bool headless = s_headless;
    if (!headless)
        nuvio_input_open(s_user_id);
    nuvio_control_set_playing(1);
    /* in the headset: the big screen, the lights down - for a film the viewer
     * watches, not music or a theme behind the menus */
    const bool vr_cinema = !headless && s.req.item_type != "audio";
    bool vr_cinema_on = false;   /* from the first picture: while it opens, the room with its art */
    jelly5_vr_take_worn_change(nullptr);   /* (a change from before the film, in the menus, is not this film's) */
    bool vr_paused = false;   /* this film was paused by the headset coming off */
    int vr_pause_settle = 0;  /* polls until that pause shows (it may take a moment) */
    nuvio_subs_close();
    nuvio_subs_set_style(&s.req.prefs.style);
    nuvio_subs_set_delay_ms(0);
    add_request_subtitles(s.req, playing_source(s.req));
    if (!s.req.subtitle_requests.empty()) {
        SubFetch *f = new SubFetch{s.req.subtitle_requests, s.req.prefs.subtitle_langs, session};
        pthread_t t;
        if (pthread_create(&t, nullptr, subtitle_fetch_thread, f) == 0)
            pthread_detach(t);
        else
            delete f;
    }

    screen = kScreenPlayer;   /* the engine's threads run only "on the player screen" */
    if (!headless)
        evo_agc_runtime_set_player_mode(1);
    s.open_started = now_s();
    s_osd.begin(&s.req, s.open_started);
    if (s.req.light_color)
        nuvio_input_set_lightbar(s.req.light_color);   /* the controller glows in the title's colour */
    evo_pb_set_av_offset(settings::get().local.audio_delay_ms / 1000.0);   /* Innstillinger: Lydforsinkelse */
    /* Innstillinger: Oppskalering. The runtime uses it only for an SDR picture smaller than
     * the one on the TV, and steps down by itself when the GPU runs out of time. */
    evo_agc_upscale_set_mode(settings::get().local.upscale);
    evo_demux_set_net_readahead_s(settings::get().local.buffer_s);   /* Innstillinger: Buffer */
    /* (music and live TV have nothing to scrub) */
    const bool triggers = !headless && s.req.item_type != "audio" && !s.req.live;
    if (triggers)
        nuvio_input_trigger_resistance(1);   /* L2/R2 scrub against a resistance */
    if (headless) {
        std::lock_guard<std::mutex> g(s_now_lock);
        s_now_request = s.req;
        s_now_status = s.st;
        s_now_active = true;
        s_now_track++;
    }

    s.job.kind = 0;
    s.job.src.url = s.req.url;
    s.job.src.title = s.req.header_title();
    s.job.src.provider = "nuvio";   /* a network stream: no local resume file */
    s.job.at = s.req.start_position;
    evo_bt("nuvio: open '%s' at %.1f s", s.req.header_title().c_str(), s.req.start_position);
    start_job(s.job);

    double last_report = 0, last_diag = 0, last_auto = 0;
    unsigned overlay_frames = 0;
    bool seen_active = false;
    std::vector<OsdCommand> cmds;

    while (!s.done) {
        const double now = now_s();
        s.st.now = now;
        cmds.clear();
        if (!headless) {   /* PS VR2 on or off during the film (R3, the headset on or off): said here */
            const char *why = "";
            const int ev = jelly5_vr_take_event(&why);
            if (ev == 1)
                s_osd.toast(T("PS VR2: sett på hodesettet"), now);
            else if (ev == 2)
                s_osd.toast(T("PS VR2: av"), now);
            else if (ev == 3)
                s_osd.toast(T("PS VR2 kunne ikke starte") + std::string("\n") + vr_reason_text(why), now);
        }

        /* Background open / audio switch finished? */
        if (s.job.running && s.job.done) {
            finish_job(s.job);
            s.st.switching = false;
            if (s.job.kind == 0) {
                if (s.cancel) {
                    s.done = true;
                    s.res.state = "stopped";
                } else if (!s.job.ok && s.drop_retries > 0) {
                    connection_dropped(s, now, true);   /* still gone: wait and try again */
                } else if (!s.job.ok) {
                    s.failed = true;
                    s.error = s.req.str("open_failed", "This stream could not be opened. The link may have "
                                                       "expired, or the source is unavailable.");
                    evo_bt("nuvio: open failed");
                } else {
                    s.opened = true;
                    if (s.req.live)   /* (before the first picture, behind the tuning screen) */
                        evo_demux_rebuffer(live_cushion_us(s), 8000);
                    nuvio_subs_open(play_fmt, video_stream_index);
                    refresh_audio(s);
                    restore_subtitles(s);
                    auto_select_subtitles(s);
                    s.st.quality_line = quality_line();
                    seen_active = false;
                    evo_bt("nuvio: open ok - %s", s.st.quality_line.c_str());
                    /* Profile 5 is rebuilt on the GPU; only a build without that
                     * pipeline would still show it in the wrong colours. */
                    /* The hardware decoder hung earlier (the watchdog in
                     * evo_vdec_native.c): everything plays on the software
                     * decoder until the app is restarted. Say so. */
                    if (video_stream_index >= 0 && evo_vdec_native_hung())
                        s_osd.toast(s.req.str("decoder_hung",
                                              "The hardware decoder stopped responding. Restart Jelly5 to use it again."),
                                    now);
                    else if (play_fmt && video_stream_index >= 0 &&
                        dolby_vision_profile(play_fmt->streams[video_stream_index]->codecpar) == 5 &&
                        !evo_agc_runtime_pipeline_valid(EVO_AGC_PIPE_VIDEO_DV5))
                        s_osd.toast(s.req.str("dv5_unsupported",
                                              "Dolby Vision profile 5 can't be shown on PS5 - colours may be off. Try another source."),
                                    now);
                }
            } else {
                refresh_audio(s);
                s.st.quality_line = quality_line();
                if (!s.job.ok)
                    s_osd.toast(s.req.str("audio_switch_failed", "That audio track could not be played"), now);
            }
            if (s.done)
                break;
        }
        if (s.retry_at > 0 && now >= s.retry_at && !s.job.running) {   /* a dropped stream: try again */
            s.retry_at = 0;
            reopen_at(s, s.drop_pos);
        }
        const bool engine_ready = s.opened && !s.job.running;

        /* Input. */
        nuvio_input_state in;
        if (headless)
            std::memset(&in, 0, sizeof in);   /* the app has the controller */
        else
            nuvio_input_poll(&in);
        if (!headless)
            jelly5_vr_auto(settings::get().local.vr_auto ? 1 : 0);   /* the headset on: VR, off: the TV */
        if (nuvio_control_take_stop() || nuvio_control_quit_requested() || (stop && *stop)) {
            if (s.job.running && !s.opened) {
                s.cancel = true;
            } else {
                s.done = true;
                s.res.state = "stopped";
                break;
            }
        }

        /* Status. */
        s.st.started = s.started;
        s.st.error = s.error;
        if (engine_ready && !s.failed) {
            const bool active = s_pb->isActive();
            if (active)
                seen_active = true;
            s.st.paused = s_pb->isPaused();
            if (vr_cinema) {   /* PS VR2: the headset off the head pauses the film; on again, what
                                * that paused plays on (a pause of the viewer's own stays) */
                if (vr_pause_settle > 0)
                    vr_pause_settle--;
                else if (vr_paused && !s.st.paused)
                    vr_paused = false;   /* the viewer played it on meanwhile: theirs from now */
                int worn = 1;
                if (jelly5_vr_take_worn_change(&worn)) {
                    if (!worn && !s.st.paused && !s.req.live) {
                        s_pb->togglePause();
                        vr_paused = true;
                        vr_pause_settle = 60;
                    } else if (worn && vr_paused) {
                        if (s_pb->isPaused())
                            s_pb->togglePause();
                        vr_paused = false;
                    }
                }
            }
            s.st.position = s_pb->getPositionSeconds();
            s.st.duration = s_pb->getDurationSeconds();
            int vq = 0, aq = 0, ab = 0;
            evo_pb_queue_depth(&vq, &aq, &ab);
            s.st.buffered = s.st.position + evo_demux_buffered_s();
            sync_poll(s, now);
            sync_scale_follow(s);
            s.st.sync_running = evo_subsync_running() != 0;
            s.st.sync_progress = evo_subsync_progress();
            s.st.sync_possible = s.st.sync_running || sync_possible(s);
            s.st.sync_result = s.sync_track == nuvio_subs_selected() ? s.sync_result : std::string();
            static double s_stats_at = 0;
            if (s_osd.stats_shown() && now - s_stats_at >= 1.0) {
                s_stats_at = now;
                s.st.stats = playback_stats(s);
            }
            if (!s.started) {
                s.st.open_progress = evo_demux_prebuffer_progress();
                s.st.open_stage = s.req.str("buffering", "Buffering\xE2\x80\xA6");
            }
            if (std::fabs(s.st.position - s.last_pos) > 0.05) {
                s.last_pos = s.st.position;
                s.last_pos_change = now;
            }
            s.st.buffering = s.started && !s.st.paused && !evo_pb_is_eof() &&
                             (pb_prebuffer_hold || (vq == 0 && now - s.last_pos_change > 0.7));
            /*
             * Underrun: the network fell behind and the video queue ran dry.
             * Left alone the decoders limp on frame by frame while audio
             * drifts ahead - a stutter for as long as the dip lasts. Hold
             * instead and refill a few seconds, longer each time it recurs
             * (a link that cannot sustain the bitrate wants more cushion per
             * stop, not more stops).
             */
            const bool starving = s.started && !s.st.paused && !pb_prebuffer_hold &&
                                  !evo_pb_is_eof() && video_stream_index >= 0 && vq == 0 &&
                                  !evo_demux_seek_busy() && !s_osd.post_play_active();
            if (!starving) {
                s.vq_empty_since = 0;
            } else if (s.vq_empty_since == 0) {
                s.vq_empty_since = now;
            } else if (now - s.vq_empty_since >= 0.15) {
                static const int64_t kRefillUs[] = {3000000, 6000000, 10000000};
                if (now - s.last_rebuffer_at > 120)
                    s.rebuffers = 0;
                /* Live: the stream comes no faster than it airs, so every second of
                 * cushion is a second more behind for as long as the channel plays. */
                if (s.req.live)
                    evo_demux_rebuffer(live_cushion_us(s), 8000);
                else
                    evo_demux_rebuffer(kRefillUs[std::min(s.rebuffers, 2)], 20000);
                s.rebuffers++;
                s.last_rebuffer_at = now;
                s.vq_empty_since = 0;
            }
            /* Hardware decoder fed but silent - packets go in, no picture comes
             * out (6 s and three dozen packets, outside seeks and pauses) - or
             * given up outright: software decoder from the same point. */
            {
                const int consumed = dbg_video_packets - vq;
                const bool watch = !g_vdec_force_ffmpeg && video_stream_index >= 0 &&
                                   evo_pb_active_backend() == EVO_VDEC_BACKEND_NATIVE &&
                                   !s.st.paused && !evo_demux_seek_busy();
                if (!watch || dbg_video_frames != s.wd_frames) {
                    s.wd_frames = dbg_video_frames;
                    s.wd_consumed = consumed;
                    s.wd_since = now;
                    s.wd_keys = evo_pb_video_keys_sent();
                }
                /* A decoder given no keyframe since its last picture is waiting, not
                 * silent: a reconnect lands in the middle of a GOP, and on a feed that
                 * keeps pausing the next keyframe can be more than 6 s away (each
                 * reopen restarted the channel from zero for the viewer). So 6 s counts
                 * only after a keyframe went in; 20 s, for a stream that never marks
                 * its keyframes, reopens regardless. */
                if (!g_vdec_force_ffmpeg && evo_pb_active_backend() == EVO_VDEC_BACKEND_NATIVE &&
                    (evo_pb_decode_fatal() ||
                     (watch && now - s.wd_since > 6.0 && consumed - s.wd_consumed > 36 &&
                      (evo_pb_video_keys_sent() > s.wd_keys || now - s.wd_since > 20.0)))) {
                    reopen_software(s, evo_pb_decode_fatal() ? "gave up" : "returns no pictures");
                    continue;
                }
            }
            if (evo_pb_decode_fatal()) {
                s.failed = true;
                s.error = s.req.str("decode_failed", "This video could not be decoded.");
            }
            if (s.started && !s.st.paused && s.st.position > s.drop_pos + 20 && s.drop_retries > 0)
                s.drop_retries = 0;   /* playing well again */
            /* Broke off early (not near the end): the connection, not the end. A live
             * channel has no end: whenever it stops, it broke off. */
            const bool early = s.req.live || (s.st.duration > 60 && s.st.position < s.st.duration - 45);
            if (!s.failed && s.started && early && s.retry_at == 0 &&
                ((seen_active && !active) || (evo_pb_is_eof() && vq == 0 && now - s.last_frame_at > 1.5))) {
                connection_dropped(s, now);
                continue;
            }
            /* Ended: the engine stopped by itself, or the last frame has shown. (Never a
             * live channel: above, its stop is a dropped connection once 1.5 s pass, and
             * this, at 0.8 s, closed it first: 2026-10-08, after 200 s of Jelly News.) */
            if (!s.req.live && !s.failed && s.started && !s_osd.post_play_active() &&
                ((seen_active && !active) ||
                 (evo_pb_is_eof() && vq == 0 &&
                  (now - s.last_frame_at > 0.8 || (s.st.duration > 0 && s.st.position >= s.st.duration - 0.3))))) {
                s.res.state = "ended";
                s_osd.playback_ended(s.st, cmds);
            }
        } else if (!s.started) {
            s.st.open_stage = s.req.str("opening", "Opening stream\xE2\x80\xA6");
            s.st.open_progress = 0;
        }
        if (!s.started && !s.failed && s.opened && now - s.open_started > 30.0) {
            s.failed = true;
            s.error = s.req.str("did_not_start", "Playback did not start. The source may be too slow or unavailable.");
        }
        s.st.error = s.error;

        s_osd.input(in, s.st, cmds);
        s_osd.tick(s.st, cmds);
        for (const OsdCommand &c : cmds) {
            if (c.cmd == OsdCmd::Stop && s.job.running && !s.opened) {
                s.cancel = true;     /* the open finishes, then we leave */
                continue;
            }
            apply(s, c);
            if (s.done)
                break;
        }
        if (s.done)
            break;

        /* Subtitles appear as addon tracks arrive. */
        if (s.opened && now - last_auto > 1.0) {
            last_auto = now;
            auto_select_subtitles(s);
        }

        /* ---- draw ---- */
        if (!headless)
            update_hdr(s.started && engine_ready && !s.failed);
        pp_video_frame f;
        std::memset(&f, 0, sizeof f);
        bool have = false, new_frame = false;
        int64_t pts = s.last_pts;
        if (engine_ready && !s.failed) {
            have = !headless && pp_playback_get_video_frame(&g_pp_pb, &f) && f.ready;
            pts = g_pp_pb.display_pts_us;
            new_frame = have && (pts != s.last_pts || g_pp_pb.seek_discarding);
            if (have && !s.started) {
                s.started = true;
                s.st.started = true;
                evo_bt("nuvio: first frame %ux%u ten_bit=%d trc=%d after %.2f s", f.disp_w, f.disp_h,
                       f.ten_bit, f.color_trc, now - s.open_started);
            }
            if (new_frame)
                s.last_frame_at = now;
            /* Jelly5: music has no frames. It has started once the clock moves, and its
             * "last frame" is the clock moving (the demuxer reaches the end of a song
             * long before the speakers do). */
            if (video_stream_index < 0 && s_pb->isMusicMode()) {
                if (!s.started && s.st.position > 0.05) {
                    s.started = true;
                    s.st.started = true;
                    evo_bt("nuvio: music started after %.2f s", now - s.open_started);
                }
                if (s.started && now - s.last_pos_change < 0.3)
                    s.last_frame_at = now;
            }
        }

        if (headless) {   /* the app draws: publish, then pace the loop */
            {
                std::lock_guard<std::mutex> g(s_now_lock);
                s_now_status = s.st;
            }
            usleep(10000);
            if (now - last_report >= 1.0 && s.started) {
                last_report = now;
                report_progress(s);
            }
            continue;
        }

        bool sub_changed = false;
        if (s.started && have)
            sub_changed = nuvio_subs_render(&s_sub_canvas, pts, video_rect(f), s_osd.subtitle_lift()) != 0;
        const bool osd_changed = s_osd.wants_frame(s.st);
        /* A frame is drawn when something in it changed: a new picture, subtitles, the
         * interface. (A per-buffer "stale" check redrew the same picture on every
         * pass - its pts were never recorded - so each frame was drawn about twice.)
         * The last flipped buffer stays on screen in between. */
        if (new_frame || sub_changed || osd_changed || jelly5_vr_active()) {
            if (vr_cinema && !vr_cinema_on && (s.st.started || !s.st.error.empty())) {
                jelly5_vr_set_cinema(1);
                vr_cinema_on = true;
                if (jelly5_vr_active())
                    s_osd.loading_gone();
            }
            jelly5_vr_shot_label(vr_cinema && !vr_cinema_on ? "player_opening" : "player");
            jelly5_vr_begin_frame();
            evo_agc_runtime_frame_begin();
            evo_agc_runtime_clear_black();
            if (have) {
                const int is_direct =
                    (evo_pb_active_backend() == EVO_VDEC_BACKEND_NATIVE && !f.held && f.uv != nullptr) ? 1 : 0;
                evo_agc_blit_yuv(f.y, f.y_pitch, f.uv, f.uv_pitch, f.u, f.u_pitch, f.v, f.v_pitch,
                                 (int)f.coded_w, (int)f.coded_h, (int)f.disp_w, (int)f.disp_h,
                                 video_pixel_aspect(), (int)s_pb->getViewMode(), f.ten_bit,
                                 f.color_trc, is_direct, pts);
                s.last_pts = pts;
                if (f.disp_h)   /* PS VR2: where the picture sits, for a 180 film's dome */
                    evo_agc_vr_set_video_aspect((float)f.disp_w * video_pixel_aspect() / (float)f.disp_h);
                /* The upscaler went over the GPU's time and stepped down (once per step). */
                const int capped = evo_agc_upscale_take_downgrade();
                if (capped >= 0)
                    s_osd.toast(capped == EVO_AGC_UPSCALE_AI      ? T("Oppskalering: bruker et mindre AI-nett, GPU-en rakk ikke mer")
                                : capped == EVO_AGC_UPSCALE_SHARP ? T("Oppskalering: bruker Skarp, GPU-en rakk ikke AI")
                                                                  : T("Oppskalering er slått av: GPU-en rakk det ikke"),
                                now);
            }
            if (!vr_cinema || vr_cinema_on)
                evo_agc_vr_capture_video();   /* PS VR2: the film apart from subtitles and menus */
            if (have && (nuvio_subs_visible() || sub_changed))
                evo_agc_composite_overlay(0, s_sub_canvas.px, CW, CH, sub_changed ? 1 : 0, 1.0f);
            evo_agc_vr_set_controls(s_osd.controls_shown() ? 1 : 0);
            gfx::begin_overlay();
            s_osd.draw(s.st);
            gfx::end_overlay();   /* also frees what art::tick evicted, the OSD's old text */
            if ((++overlay_frames % 120) == 0)
                gfx::collect();   /* the text cache, as main's loop does */
#ifdef JELLY5_LOG_HOST
            {   /* development builds: frame timing, split by whether the interface (glass) is up */
                static perf::Frames video_perf("video");
                const double done = now_s();
                video_perf.note((done - now) * 1000.0, done, osd_changed ? "(interface up)" : nullptr);
            }
#endif
        } else {
            usleep(2000);
        }

        if (now - last_report >= 1.0 && s.started) {
            last_report = now;
            report_progress(s);
        }
#ifdef JELLY5_LOG_HOST   /* dev builds: the engine's state every 5 s */
        if (now - last_diag >= 5.0 && engine_ready) {
            last_diag = now;
            int vq = 0, aq = 0, ab = 0;
            evo_pb_queue_depth(&vq, &aq, &ab);
            evo_bt("nuvio: pos=%.1f/%.1f paused=%d buffering=%d vq=%d aq=%d ab=%d buf=%.1fs demux=%d eof=%d ringfb=%lu vpk=%d vfr=%d ctl=%u/%d vclk=%.2f aclk=%.2f",
                   s.st.position, s.st.duration, (int)s.st.paused, (int)s.st.buffering, vq, aq, ab,
                   evo_demux_buffered_s(), evo_demux_state, evo_pb_is_eof(),
                   (unsigned long)packet_queue_ring_fallbacks,
                   dbg_video_packets, dbg_video_frames, nuvio_control_beats, nuvio_control_stage,
                   evo_pb_video_clock_s(), evo_pb_audio_clock_s());
            evo_log_alloc_state("play");
        }
#else
        (void)last_diag;
#endif
    }

    /* ---- leave ---- */
    evo_agc_vr_set_controls(0);
    if (vr_cinema)
        jelly5_vr_set_cinema(0);
    s_session++;
    finish_job(s.job);
    /* Left while a dropped stream waits to retry: the engine was stopped (its
     * position is 0), so the resume point is where the stream broke off. */
    s.res.position = s.retry_at > 0 ? s.drop_pos : s.started ? s_pb->getPositionSeconds() : s.req.start_position;
    s.res.duration = s_pb->getDurationSeconds();
    if (s.failed && s.res.error.empty())
        s.res.error = s.error;
    if (s.res.state.empty())
        s.res.state = s.failed ? "error" : "stopped";
    s.res.group_end = s_osd.group_end();
    s_osd.still_watching(&s.res.autoplay_count, &s.res.autoplay_idle);
    if (!s.st.audio.empty() && s.st.audio_active >= 0)
        s.res.audio_lang = s.st.audio[s.st.audio_active].lang;
    {
        nuvio_sub_track t;
        const int sel = nuvio_subs_selected();
        s.res.subtitles_on = sel >= 0;
        if (sel >= 0 && nuvio_subs_track(sel, &t) == 0)
            s.res.subtitle_lang = t.lang;
        s.res.subtitle_delay_ms = nuvio_subs_delay_ms();
    }
    evo_bt("nuvio: %s at %.1f / %.1f s%s%s%s%s", s.res.state.c_str(), s.res.position, s.res.duration,
           s.res.action.empty() ? "" : " -> ", s.res.action.c_str(), s.res.error.empty() ? "" : " - ",
           s.res.error.c_str());
    sync_cancel(s);
    s_pb->stopPlayback();
    screen = kScreenNone;
    nuvio_subs_close();
    if (!headless)
        ui_image_clear();   /* headless, the app's own artwork is in it */
    s_osd.end();
    if (headless) {
        std::lock_guard<std::mutex> g(s_now_lock);
        s_now_active = false;
    } else if (s.req.item_type == "audio") {
        /* Jelly5: music stays in player mode from one track to the next - leaving it
         * and coming back blanked the screen at every change. jelly5_playback calls
         * nuvio_player_leave when the queue is done. */
        s_left_in_player = true;
    } else {
        update_hdr(false);
        /* Jelly5: no black frame on the way out - the last picture stays up until
         * the app draws its own first frame, which follows at once. */
        evo_agc_runtime_set_player_mode(0);
    }
    nuvio_control_set_playing(0);
    nuvio_input_reset_lightbar();   /* back to the PS5 user's colour */
    if (triggers)
        nuvio_input_trigger_resistance(0);
    if (!headless)
        nuvio_input_close();
    evo_boot_log_flush();
    nuvio_bridge_state_json(nuvio_result_json(s.req, s.res).c_str());
}
