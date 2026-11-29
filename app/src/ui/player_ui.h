/*
 * Jelly5 — Jellyfin for PS5
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The player's interface, drawn on the GPU over the video: the Netflix TV
 * layout in Jelly5's look (glass panels, white focus pills, soft shadows).
 * It replaces NuvioOsd behind the same contract: the player feeds it a status
 * every frame and the controller's input, and it answers with the same
 * commands (pause, seek, pick a track, next episode).
 *
 *   loading     the title's backdrop only (dots if the stream is slow to open)
 *   controls    at the bottom: the title, the progress bar (intro and credits
 *               marked) with the time left, and a row of buttons:
 *               Pause · Episoder · Lyd og undertekster · Neste episode
 *   scrubbing   Left/Right on the bar (or with the controls hidden) moves a
 *               playhead, accelerating; a bubble shows the time. L2/R2 scrub
 *               the same way (hold to go faster); L1/R1 step through chapters
 *               (or jump 10 s when there are none)
 *   overlays    glass panels over the dimmed picture. Lyd og undertekster:
 *               audio and subtitle columns, "Tilpass undertekster" opens style
 *               and timing in a third. Episoder: seasons left, episodes right
 *   skip / next "Hopp over intro" and the next-episode card, Cross acts
 *   music       a now-playing screen instead: the album's cover, the track,
 *               artist and album, the bar; Cross pauses, L1/R1 change track
 *   live TV     the channel and what airs on it instead of the bar (how far the
 *               programme has come, what follows); no seeking. L1/R1 change
 *               channel, △ the channel list (what airs on each, now and next),
 *               "Forrige kanal" goes back to the one before
 */
#pragma once

#include "gfx/gfx.h"
#include "nuvio_osd.h"   /* NuvioStatus, OsdCommand */
#include "app/livetv.h"
#include "app/remote.h"
#include "app/segments.h"
#include "ui/anim.h"
#include "ui/screen.h"
#include "ui/still_watching.h"

#include <string>
#include <vector>

namespace ui {

class PlayerUi {
public:
    void begin(const NuvioRequest *req, double now, bool reopen = false);
    void end();
    bool group_end() const { return m_group_end; }   /* ended as a SyncPlay group's item */
    bool stats_shown() const { return m_stats; }   /* L3: the playback info panel */
    bool controls_shown() const { return m_controls; }
    void loading_gone() { a_loading.snap(0.f); }   /* PS VR2: the cinema came; no fade over the film */
    bool seeking() const { return m_seeking; }     /* a scrub waits to be committed (○ cancels it) */

    /* The controller. In a SyncPlay group, pause, seek and next go to the group
     * (which then tells everyone, this player included). */
    void input(const nuvio_input_state &in, const NuvioStatus &st, std::vector<OsdCommand> &out);
    /* poll_remote: take the phone's commands (the player does; a copy drawn by the
     * app for music behind the menus must not). */
    void tick(const NuvioStatus &st, std::vector<OsdCommand> &out, bool poll_remote = true);
    /* Draws into the current frame (after the video and subtitles). */
    void draw(const NuvioStatus &st);
    /* Something is moving or changed: the player should present a frame. */
    bool wants_frame(const NuvioStatus &st);

    bool visible() const { return true; }
    float subtitle_lift() const;
    void toast(const std::string &text, double now);
    void playback_ended(const NuvioStatus &st, std::vector<OsdCommand> &out);
    void note_subtitle_choice() { m_dirty = true; }
    /* Asking "Ser du fortsatt på?" at an episode's end: the player neither ends
     * nor refills, and the server is told it is paused. */
    bool post_play_active() const { return m_asking; }
    /* For the next episode's request (the chain carries them on). */
    void still_watching(int *count, double *idle) const
    {
        *count = m_still.count;
        *idle = m_still.idle;
    }

private:
    enum class Overlay { None, Tracks, Episodes, Chapters, Channels };
    enum class Zone { Bar, Buttons };
    enum class Button { PlayPause, Episodes, Chapters, Tracks, Speed, Next, Channels, PrevChannel };

    /* Live TV. */
    bool m_live = false;                /* no end, no seeking */
    bool m_channel = false;             /* a channel: zapping and the channel list (not a recording in progress) */
    livetv::GuideRef m_guide;
    unsigned m_guide_version = 0;
    int m_ch_index = 0;                 /* the channel list's focus */
    Anim m_ch_scroll;
    Drop m_ch_drop;
    livetv::GuideRef guide();           /* the latest snapshot (held by the caller while it reads) */
    int playing_channel();              /* this channel's place in the guide, -1: not in it */
    void zap(const std::string &channel_id, std::vector<OsdCommand> &out);
    void zap_step(int dir, std::vector<OsdCommand> &out);
    void channels_input(uint32_t p, std::vector<OsdCommand> &out);
    void draw_channels(float a, float dt);
    void draw_live_info(const NuvioStatus &st, float a);   /* the controls' lower part, live */

    void show_controls(double now, Zone zone);
    void seek_step(int dir, const NuvioStatus &st, double now);
    /* L2/R2 held: scrub at a speed set by how hard the trigger is pressed. */
    void analog_scrub(const nuvio_input_state &in, const NuvioStatus &st);
    double m_trig_at = 0, m_trig_down_at = 0;
    /* Media segments (app/segments.h: the viewer's choice per type, Android TV's rules). */
    int current_skip(const NuvioStatus &st) const;    /* the segment whose skip button is up, or -1 */
    void segment_tick(const NuvioStatus &st, std::vector<OsdCommand> &out);
    segments::Action action_of(int type) const;
    bool card_possible() const;                       /* the next-episode card can come at the credits */
    double skip_target(const NuvioStatus &st, int i) const;
    double card_start(const NuvioStatus &st) const;   /* when the next-episode card comes up */
    bool next_card(const NuvioStatus &st) const;
    bool has_next() const;   /* music: the queue's play order, not the request's next track */
    std::vector<Button> buttons() const;
    std::vector<int> seasons() const;
    std::vector<int> episodes_in(int season) const;   /* indices into m_req->episodes */
    void open_overlay(Overlay o);
    /* The next episode by itself (the countdown, the end): or the question first. */
    void autoplay_next(const NuvioStatus &st, std::vector<OsdCommand> &out, bool ended);
    void answer_still(bool go, std::vector<OsdCommand> &out);
    void draw_still(const NuvioStatus &st);
    StillWatching m_still;
    bool m_asking = false;   /* "Ser du fortsatt på?" is up */
    bool m_ask_hold = false;   /* asked before the end: kept paused under it */
    double m_ask_paused_at = -1;
    Anim a_ask;

    void tracks_input(uint32_t p, const NuvioStatus &st, std::vector<OsdCommand> &out);
    void episodes_input(uint32_t p, std::vector<OsdCommand> &out);

    void draw_loading(const NuvioStatus &st);
    void draw_controls(const NuvioStatus &st);
    void draw_bar(const NuvioStatus &st, float a);
    void draw_skip_next(const NuvioStatus &st);
    void draw_tracks(const NuvioStatus &st, float a);
    void find_input(uint32_t p);
    void draw_episodes(float a, float dt);
    void draw_error(const NuvioStatus &st);
    void music_input(uint32_t p, const NuvioStatus &st, std::vector<OsdCommand> &out);
    void previous_track(const NuvioStatus &st, std::vector<OsdCommand> &out);
    /* Commands from a phone controlling the PS5 (app/remote). */
    void remote_poll(const NuvioStatus &st, std::vector<OsdCommand> &out);
    void remote_do(const remote::Command &c, const NuvioStatus &st, std::vector<OsdCommand> &out);
    void input_local(const nuvio_input_state &in, const NuvioStatus &st, std::vector<OsdCommand> &out);
    void to_group(const NuvioStatus &st, std::vector<OsdCommand> &out, size_t first);
    bool in_group() const;
    std::vector<remote::Command> m_scheduled;   /* SyncPlay: commands for a set moment */
    bool m_group_ready = false;                  /* SyncPlay: Ready sent for this playback */
    bool m_group_handoff = false;                /* SyncPlay: stopping for the group's next entry */
    bool m_group_end = false;                    /* SyncPlay: ended in a group: its queue goes on */
    bool m_group_stalled = false;                /* SyncPlay: Buffering sent, Ready not yet */
    double m_group_seek = -1;                    /* SyncPlay: a group seek's target, until Ready */
    double m_group_seek_since = 0, m_group_seek_from = 0, m_group_seek_landed = -1;
    bool m_group_seek_owed = false;              /* SyncPlay: a seek cut short still owes Ready */
    void draw_music(const NuvioStatus &st);
    void draw_lyrics(const NuvioStatus &st, float x, float w, float top, float bottom);

    const NuvioRequest *m_req = nullptr;
    bool m_music = false;               /* an audio track: the now-playing screen */
    double m_now = 0, m_last = 0, m_load_since = 0;
    bool m_dirty = true;

    bool m_controls = false, m_shown_once = false;
    double m_hide_at = 0;
    double m_input_at = -1e9;   /* the viewer's last press */
    int m_skip_seen = -1;       /* the skip segment last shown (its focus on arrival) */
    Zone m_zone = Zone::Buttons;
    int m_button = 0;
    Anim a_controls, a_loading, a_overlay, a_skip, a_next, a_spinner, a_toast, a_error, a_flash, a_stats, a_vrfmt;
    bool m_stats = false;
    bool m_vrfmt = false;        /* PS VR2 (L3 in the headset): how the film is shown */
    int m_vr_row = 0;            /* 0 view, 1 3D, 2 swap eyes */
    void draw_vr_format();
    bool vr_format_input(uint32_t p);
    Drop m_btn_drop, m_tracks_drop, m_season_drop, m_ep_drop;   /* the focus, as everywhere: a glass drop */
    void draw_stats(const NuvioStatus &st);
    std::string m_flash_icon;           /* "play" / "pause", flashed in the centre */

    bool m_seeking = false;
    double m_seek_target = 0, m_seek_commit_at = 0, m_seek_last_step = 0;
    float m_seek_step = 10;

    bool m_skip_done[16] = {};          /* skipped (or asked to): until the position leaves it */
    double m_skip_since[16] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};   /* in it since */
    double m_prev_pos = -1;             /* the position last tick: did playback run into a segment */
    double m_auto_target = -1, m_auto_at = 0;   /* where the app's own last skip lands, and when it was asked */
    bool m_card_dismissed = false;
    bool m_card_seen = false;           /* the card was up last tick (its focus on arrival) */
    double m_card_since = -1;           /* the next-episode countdown */
    Drop m_card_drop;                   /* the card's focus */
    bool m_card_focus = false;          /* ✕ plays it (kept while it fades out) */

    Overlay m_overlay = Overlay::None;
    Overlay m_overlay_drawn = Overlay::None;   /* kept while it fades out */
    /* Tracks: 0 audio, 1 subtitles, 2 style (when open); the row in each. */
    int m_col = 0;
    int m_rows[3] = {0, 0, 0};
    bool m_style_open = false;
    bool m_find_open = false;           /* column 2 is "Søk etter undertekster" */
    int m_subs_seen = 0;                /* the subtitle count the focus was placed for */
    void keep_sub_rows();
    std::vector<std::string> m_find_langs;
    int m_find_lang = 0;
    /* Episodes: 0 seasons, 1 episodes. */
    int m_ep_col = 1, m_ep_season = 0, m_ep_index = 0;
    Anim m_ep_scroll, m_ep_season_scroll;   /* the episode list; the season column, when it overflows */
    int m_chap = 0;                     /* the chapter menu: the focused chapter */
    Anim m_chap_scroll;
    Drop m_chap_drop;
    Drop m_skip_drop;   /* the skip button's focus */
    void draw_chapters(const NuvioStatus &st, float a, float dt);
    /* A trickplay thumbnail of the moment `pos` into r; false without trickplay. */
    bool trick_thumb(const gfx::Rect &r, double pos, float a, float radius);
    Anim m_lyric_scroll;                /* music: the lyrics' line, eased */
    float m_dt = 0;                     /* this frame's step (draw sets m_last first) */

    std::string m_toast;
    double m_toast_until = 0;
};

} // namespace ui
