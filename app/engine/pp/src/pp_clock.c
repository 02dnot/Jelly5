#include "pp_clock.h"

#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/time.h>

static uint64_t now_us(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000ull + (uint64_t)tv.tv_usec;
}

void pp_clock_init(pp_clock *c, int64_t max_late_us, int64_t max_early_us)
{
    if (!c)
        return;
    memset(c, 0, sizeof(*c));
    c->max_late_us = max_late_us > 0 ? max_late_us : 80000;
    c->max_early_us = max_early_us > 0 ? max_early_us : 250000;
    c->stats.min_lag_us = INT64_MAX;
}

void pp_clock_start(pp_clock *c, int64_t first_pts_us)
{
    if (!c)
        return;
    c->host_start_us = now_us();
    c->media_start_pts_us = first_pts_us;
    c->started = 1;
    c->paused = 0;
    c->pause_host_us = 0;
    c->media_at_pause_us = 0;
    c->last_present_host_us = c->host_start_us;
}

int64_t pp_clock_media_us(const pp_clock *c)
{
    uint64_t elapsed;
    if (!c || !c->started)
        return 0;
    if (c->paused)
        return c->media_at_pause_us;
    elapsed = now_us() - c->host_start_us;
    if (c->speed > 0.0 && c->speed != 1.0)
        return c->media_start_pts_us + (int64_t)((double)elapsed * c->speed);
    return c->media_start_pts_us + (int64_t)elapsed;
}

void pp_clock_set_speed(pp_clock *c, double speed)
{
    const double now = c && c->speed > 0.0 ? c->speed : 1.0;
    if (!c || speed <= 0.0 || speed == now)
        return;
    if (c->started && !c->paused) {   /* re-anchor here, so the media time does not jump */
        c->media_start_pts_us = pp_clock_media_us(c);
        c->host_start_us = now_us();
    } else if (c->started && c->paused) {   /* resume adds the pause to host_start */
        c->media_start_pts_us = c->media_at_pause_us;
        c->host_start_us = c->pause_host_us;
    }
    c->speed = speed;
}

static void note_lag(pp_clock *c, int64_t lag)
{
    c->stats.last_lag_us = lag;
    c->stats.sum_lag_us += lag;
    c->stats.lag_samples++;
    if (lag > c->stats.max_lag_us)
        c->stats.max_lag_us = lag;
    if (lag < c->stats.min_lag_us)
        c->stats.min_lag_us = lag;
}

void pp_clock_pause(pp_clock *c)
{
    if (!c || !c->started || c->paused)
        return;
    c->media_at_pause_us = pp_clock_media_us(c);
    c->pause_host_us = now_us();
    c->follow_n = 0;
    c->paused = 1;
    c->stats.pause_count++;
}

void pp_clock_resume(pp_clock *c)
{
    uint64_t paused_dur;
    if (!c || !c->started || !c->paused)
        return;
    paused_dur = now_us() - c->pause_host_us;
    /* Shift anchor forward so media timeline does not jump during pause. */
    c->host_start_us += paused_dur;
    c->paused = 0;
    c->pause_host_us = 0;
    c->stats.resume_count++;
}

void pp_clock_reanchor(pp_clock *c, int64_t pts_us)
{
    if (!c)
        return;
    c->host_start_us = now_us();
    c->media_start_pts_us = pts_us;
    c->started = 1;
    c->paused = 0;
    c->pause_host_us = 0;
    c->media_at_pause_us = 0;
    c->stats.reset_count++;
}

void pp_clock_reset(pp_clock *c)
{
    int64_t max_late, max_early;
    pp_clock_stats kept;
    if (!c)
        return;
    double speed = c->speed;
    max_late = c->max_late_us;
    max_early = c->max_early_us;
    kept = c->stats;
    memset(c, 0, sizeof(*c));
    c->speed = speed;
    c->max_late_us = max_late;
    c->max_early_us = max_early;
    c->stats = kept;
    c->stats.reset_count++;
    c->stats.min_lag_us = INT64_MAX;
    c->stats.max_lag_us = 0;
    c->stats.sum_lag_us = 0;
    c->stats.lag_samples = 0;
    c->stats.last_lag_us = 0;
}

int pp_clock_is_paused(const pp_clock *c)
{
    return c && c->paused;
}

/*
 * Jelly5: keep up with the sound. The port plays out what it holds after a pause,
 * while this clock stops at once, so every pause left the picture 40-100 ms further
 * behind; the audio-master gate only holds back a picture that is ahead.
 *
 * The sound's clock moves a block (43 ms) at a time, so only the smallest lead in a
 * window counts. The window is 48 frames because at 24 fps a frame is nearly as long
 * as a block: a shorter one sees only part of the step. Leads past the late limit
 * are timeline jumps, left to the re-anchoring in pp_clock_wait_or_drop.
 */
#define FOLLOW_FRAMES  48
#define FOLLOW_MAX_US  40000   /* a lead up to this is left alone */
#define FOLLOW_KEEP_US 20000   /* what a correction leaves */

void pp_clock_follow(pp_clock *c, int64_t sound_us)
{
    int64_t lead;
    if (!c || !c->started || c->paused)
        return;
    lead = sound_us - pp_clock_media_us(c);
    if (c->follow_n == 0 || lead < c->follow_min_us)
        c->follow_min_us = lead;
    if (++c->follow_n < FOLLOW_FRAMES)
        return;
    c->follow_n = 0;
    if (c->follow_min_us > FOLLOW_MAX_US && c->follow_min_us < c->max_late_us)
        c->media_start_pts_us += c->follow_min_us - FOLLOW_KEEP_US;
}

int pp_clock_wait_or_drop(pp_clock *c, int64_t pts_us)
{
    int64_t media, lag, early;

    if (!c)
        return PP_CLOCK_PRESENT;

    /* While paused, do not sleep or drop — caller should not push frames. */
    if (c->paused)
        return PP_CLOCK_DROP;

    if (!c->started)
        pp_clock_start(c, pts_us);

    media = pp_clock_media_us(c);
    lag = media - pts_us;

    /*
     * This is a wall-clock timeline behind an audio-master
     * gate (decode_next_video_frame): the gate waits for the sound before it
     * hands a frame over, so a frame that arrives here is due or late by the
     * sound's reckoning. Two cases where this timeline, not the frame, is the
     * one that is off:
     *  - the frame is EARLY by more than the pacing window: the gate skipped
     *    ahead to the sound (a timestamp jump, a catch-up) and this timeline
     *    stayed behind. Sleeping max_early for every frame throttled the decode
     *    loop, the gate answered by skipping more frames, and the picture ran
     *    at ~10 fps with every second frame missing (77 of 125 frames a
     *    second). Re-anchor on the frame and show it.
     *  - the frame is LATE by more than max_late and nothing has been shown
     *    for longer than that: a rebuffer hold, a stall, a reconnect. This
     *    timeline ran on while nothing was pushed; dropping the next 20 frames
     *    (0.8 s of picture) before re-anchoring was the old recovery.
     * Within the window nothing changes: small jitter is still paced here.
     */
    {
        const uint64_t now = now_us();
        const int idle = c->last_present_host_us != 0 &&
                         (int64_t)(now - c->last_present_host_us) > c->max_late_us;
        if ((lag < 0 && -lag > c->max_early_us) || (lag > c->max_late_us && idle)) {
            pp_clock_reanchor(c, pts_us);
            c->last_present_host_us = now;
            note_lag(c, 0);
            c->stats.on_time_presents++;
            return PP_CLOCK_PRESENT;
        }
    }

    if (lag > c->max_late_us) {
        note_lag(c, lag);
        c->stats.late_drops++;
        return PP_CLOCK_DROP;
    }

    if (lag < 0) {
        early = -lag;
        if (early > c->max_early_us)
            early = c->max_early_us;
        if (early > 500) {
            c->stats.wait_count++;
            c->stats.early_sleeps++;
            c->stats.wait_us_total += (uint64_t)early;
            /* early is media time; at another speed it passes faster or slower */
            usleep((useconds_t)(c->speed > 0.0 ? (double)early / c->speed : (double)early));
        }
        if (c->paused)
            return PP_CLOCK_DROP;
        media = pp_clock_media_us(c);
        lag = media - pts_us;
        if (lag > c->max_late_us) {
            note_lag(c, lag);
            c->stats.late_drops++;
            return PP_CLOCK_DROP;
        }
    }

    note_lag(c, lag);
    c->stats.on_time_presents++;
    c->last_present_host_us = now_us();
    return PP_CLOCK_PRESENT;
}

void pp_clock_get_stats(const pp_clock *c, pp_clock_stats *out)
{
    if (!c || !out)
        return;
    *out = c->stats;
}
