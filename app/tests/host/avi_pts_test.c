/* Jelly5 — Jellyfin for PS5
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Every picture of a file must reach the screen with its own time. The player
 * draws a frame when its time differs from the last one's, so frames without a
 * time (AVI: MPEG-4 with B-frames has a dts only) stood still while the sound
 * went on. Runs the app's own FFmpeg decoder seam and presentation clock.
 *
 * avi_pts_test [--no-dts] FILE...   (--no-dts: what happened before) */
#include "evo_vdec.h"
#include "pp_playback.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <stdio.h>
#include <string.h>

static int64_t us(int64_t t, AVRational tb)
{
    return t == AV_NOPTS_VALUE ? INT64_MIN : av_rescale_q(t, tb, (AVRational){1, 1000000});
}

static int run(const char *path, int no_dts)
{
    AVFormatContext *fmt = NULL;
    if (avformat_open_input(&fmt, path, NULL, NULL) < 0 || avformat_find_stream_info(fmt, NULL) < 0)
        return 1;
    const int v = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (v < 0)
        return 1;
    const AVStream *st = fmt->streams[v];

    evo_vdec_open_params p;
    memset(&p, 0, sizeof p);
    p.backend = EVO_VDEC_BACKEND_FFMPEG;
    p.codec_id = st->codecpar->codec_id;
    p.avctx_params = st->codecpar;
    p.width = st->codecpar->width;
    p.height = st->codecpar->height;
    p.thread_count = 4;
    p.thread_type = FF_THREAD_SLICE;
    p.skip_loop_filter = p.skip_frame = p.skip_idct = EVO_VDEC_KEEP;
    evo_vdec *dec = evo_vdec_open(&p, NULL);
    if (!dec)
        return 1;

    static pp_playback pb;
    pp_playback_init(&pb);
    pp_playback_on_file_open(&pb);

    int frames = 0, untimed = 0, backwards = 0, drawn = 0, eof = 0;
    int64_t last = INT64_MIN;
    AVPacket *pkt = av_packet_alloc();
    while (!eof) {
        if (av_read_frame(fmt, pkt) < 0) {
            eof = 1;
            evo_vdec_send(dec, NULL, 0, INT64_MIN, INT64_MIN);
        } else if (pkt->stream_index != v) {
            av_packet_unref(pkt);
            continue;
        }
        for (int sent = eof;;) {
            if (!sent)
                sent = evo_vdec_send(dec, pkt->data, pkt->size, us(pkt->pts, st->time_base),
                                     no_dts ? INT64_MIN : us(pkt->dts, st->time_base)) <= 0;
            pp_frame f;
            int got = 0;
            while (evo_vdec_receive(dec, &f) == 1) {
                got = 1;
                frames++;
                if (f.pts_us == INT64_MIN)
                    untimed++;
                else if (last != INT64_MIN && f.pts_us <= last)
                    backwards++;
                pp_playback_push_frame(&pb, &f);
                if (pb.display_pts_us != last)   /* nuvio_player.cpp: new_frame */
                    drawn++;
                last = pb.display_pts_us;
            }
            if (sent && !got)
                break;
        }
        av_packet_unref(pkt);
    }
    /* The decoder's delay leaves the first picture or two of an AVI untimed. */
    const int ok = frames > 0 && untimed <= 2 && !backwards && drawn >= frames - 3;
    printf("%s %s: %d frames, %d without a time, %d backwards, %d drawn, %llu dropped late\n",
           ok ? "ok  " : "FAIL", strrchr(path, '/') ? strrchr(path, '/') + 1 : path, frames, untimed,
           backwards, drawn, (unsigned long long)pb.stats.frames_late_dropped);
    av_packet_free(&pkt);
    evo_vdec_close(dec);
    pp_playback_shutdown(&pb);
    avformat_close_input(&fmt);
    return !ok;
}

int main(int argc, char **argv)
{
    int bad = 0, no_dts = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--no-dts"))
            no_dts = 1;
        else
            bad |= run(argv[i], no_dts);
    }
    return bad;
}
