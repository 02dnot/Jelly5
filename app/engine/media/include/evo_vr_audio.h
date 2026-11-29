/*
 * evo_vr_audio - head-tracked spatial sound for Jelly5's PS VR2 player.
 *
 * Adapted from PS5VR's eng_vr_audio.c, Copyright (C) 2026 Husam Osman,
 * GPL-3.0-or-later (https://github.com/kavera001-dev/PS5VR): the renderer is
 * unchanged but for its names, its log call and a reset.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
/*
 * evo_vr_audio.h - head-tracked spatial audio rendered to stereo.
 */
#ifndef EVO_VR_AUDIO_H
#define EVO_VR_AUDIO_H

#ifdef __cplusplus
extern "C" {
#endif

/* The head's orientation in the video's space (x,y,z,w; head -> video), from
 * the tracker. tracked = 0 renders as if facing the front. */
void evo_vr_audio_set_head(const float q[4], int tracked);

/* 0: no head tracking - stereo plays as it is, other layouts as a fixed
 * binaural downmix facing the front. 1 (the default): head-tracked. */
void evo_vr_audio_set_enabled(int on);

/* A new stream: the filters' and delay lines' state starts afresh. */
void evo_vr_audio_reset(void);

/* Render `frames` interleaved samples of `ch` channels (1, 2, 8 = FFmpeg's
 * 7.1 order; 4 with ambisonic = 1: first-order AmbiX) to interleaved stereo. */
void evo_vr_audio_render(const float *in, int ch, int ambisonic, int frames, float *out);

#ifdef __cplusplus
}
#endif

#endif
