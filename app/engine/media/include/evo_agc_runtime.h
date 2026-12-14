#ifndef EVO_AGC_RUNTIME_H
#define EVO_AGC_RUNTIME_H

#include "sce/sce_agc.h"
#include "evo_agc_writer.h"
#include "evo_agc_transient_ring.h"
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    EVO_AGC_PIPE_UI = 0,
    EVO_AGC_PIPE_VIDEO_NV12 = 1,
    EVO_AGC_PIPE_VIDEO_HDR = 2,
    EVO_AGC_PIPE_VIDEO_HLG = 3,
    EVO_AGC_PIPE_VIDEO_PLANAR = 4,
    EVO_AGC_PIPE_UI_BLUR = 5,
    /* #103 upscaler. Sharp = FSR1 EASU + RCAS; AI = Anime4K CNN x2, network S
     * (4 convs) on a base PS5 and M (7 convs + a 1x1 conv split into
     * per-layer accumulate passes) on a PS5 Pro. See agc_upscale_* in
     * evo_agc_runtime.c and tools/gen_upscale_pipes.py. */
    EVO_AGC_PIPE_UP_EASU = 6,
    EVO_AGC_PIPE_UP_RCAS = 7,
    EVO_AGC_PIPE_UP_A4K_FINAL = 8,
    EVO_AGC_PIPE_UP_S_CONV0 = 9,     /* ..12 */
    EVO_AGC_PIPE_UP_M_CONV0 = 13,    /* ..19 */
    EVO_AGC_PIPE_UP_M_ACC0 = 20,     /* ..26 */
    /* Anime4K UL ("Maximum"): 7 layers x 3 RGBA16F textures, and a 1x1 conv
     * over layers 2..6 split into 5 layers x 3 outputs of accumulate passes.
     * Rows come from the generated upscale_wide_pipes.inc. */
    EVO_AGC_PIPE_UP_UL_CONV0 = 27,   /* ..47 */
    EVO_AGC_PIPE_UP_UL_ACC0 = 48,    /* ..62 */
    EVO_AGC_PIPE_UP_RGB_FINAL = 63,  /* depth-to-space with an RGB residual */
    /* Real HDR10 output (evo_agc_runtime_set_hdr_output): the scanout is
     * Bgr10A2Bt2100Pq and these replace their SDR twins when drawing to it. */
    EVO_AGC_PIPE_VIDEO_HDR_PQ = 64,  /* HDR10 source -> PQ passthrough */
    EVO_AGC_PIPE_VIDEO_HLG_PQ = 65,  /* HLG source -> PQ */
    EVO_AGC_PIPE_UI_PQ = 66,         /* OSD / subtitles at 203-nit graphics white */
    /* 8-bit HEVC carrying HLG / PQ (broadcast 4K HLG channels): the NV12
     * twins of the four P010 HDR pipelines. */
    EVO_AGC_PIPE_NV12_HDR = 67,       /* PQ  -> SDR */
    EVO_AGC_PIPE_NV12_HLG = 68,       /* HLG -> SDR */
    EVO_AGC_PIPE_NV12_HDR_PQ = 69,    /* PQ  -> HDR10 */
    EVO_AGC_PIPE_NV12_HLG_PQ = 70,    /* HLG -> HDR10 */
    EVO_AGC_PIPE_VIDEO_P010_SDR = 71, /* 10-bit P010 SDR (BT.709) */
    EVO_AGC_PIPE_VIDEO_DV5 = 72,      /* Dolby Vision profile 5 -> SDR */
    EVO_AGC_PIPE_VIDEO_DV5_PQ = 73,   /* Dolby Vision profile 5 -> HDR10 */
    EVO_AGC_PIPE_UI_GLASS = 74,       /* Jelly5: liquid glass pane (app/shaders/liquid_glass.pipe) */
    EVO_AGC_PIPE_UI_GLASS_PQ = 75,    /* Jelly5: the glass on the HDR10 scanout (PQ in, PQ out) */
    EVO_AGC_PIPE_VR_SCENE = 76,       /* Jelly5: PS VR2 room objects projected per eye (app/shaders/vr_scene.pipe) */
    EVO_AGC_PIPE_COUNT = 77,

    EVO_AGC_UP_S_CONVS = 4,
    EVO_AGC_UP_M_CONVS = 7,
    EVO_AGC_UP_UL_WIDTH = 3,
    EVO_AGC_UP_UL_LAYERS = 7,
    EVO_AGC_UP_UL_FED_FIRST = 2,     /* first layer the 1x1 conv reads */
    EVO_AGC_UP_UL_CONVS = 21,
    EVO_AGC_UP_UL_ACCS = 15,

    EVO_AGC_FRAME_SLOTS = 3,
};

/* Full-canvas RGBA8 layer surfaces for RmlUi PushLayer / CompositeLayers
 * (backdrop blur, drop-shadow, filter composition). Sized for the maximum
 * render size (4K): pitch-aligned 256, standard pitch = 4K*4 = 15360 bytes.
 * The GPU writes RGBA (no COMP_SWAP) so the C++ side can read them back via
 * the rgba8 T# swizzle; the scanout backbuffer uses COMP_SWAP=ALT for BGRA,
 * so its T# must use the bgra8 swizzle. */
#define EVO_AGC_MAX_LAYERS 4
typedef struct evo_agc_layer_surface {
    uint32_t width;          /* render-size canvas width */
    uint32_t height;         /* render-size canvas height */
    uint32_t pitch_bytes;    /* aligned to 256 */
    uint64_t gpu_addr;       /* GPU-mapped direct-mem base of the surface pixels */
    uint8_t *cpu_base;       /* CPU VA for one-time cache flush / clear */
    SceAgcRegister *mrt;     /* colour-target registers, GPU-mapped (inside gpu_regs) */
    int      in_use;         /* 1 = acquired by CompositeLayers, 0 = free */
    int      pool_index;     /* 0..EVO_AGC_MAX_LAYERS-1, for debug tracking */
} evo_agc_layer_surface_t;

/* Where each [ResourceMapping] pointer goes in the user-SGPR block, copied
 * from the compiled pipeline's PAL metadata. Callers writing user data must
 * read these rather than hardcoding dword indices. */
typedef struct evo_agc_user_data_layout {
    uint32_t vs_count;
    uint32_t ps_count;
    int32_t  vs_const_table_dword;
    int32_t  vs_vertex_table_dword;
    /* The blur pipe's BlurConstants live in the fragment stage, so its const
     * table has a PS slot; ui/video pipes leave this at -1. */
    int32_t  ps_const_table_dword;
    int32_t  ps_texture_table_dword;
} evo_agc_user_data_layout_t;

typedef struct evo_agc_pipeline {
    void            *vs_shader;
    void            *ps_shader;
    evo_agc_user_data_layout_t user_data;
    /* From the compiled pipeline's PAL metadata: which of the automatic
     * user-data values (base vertex / base instance / draw index) the shader
     * consumes. sceAgcDcbDrawIndex/DrawIndexAuto need it to emit the matching
     * packet; the psbc path passed a hardcoded 0 and 2. */
    uint64_t         draw_modifier;
    SceAgcRegister  *cx_regs;
    uint32_t         cx_reg_count;
    SceAgcRegister  *sh_regs;
    uint32_t         sh_reg_count;
    SceAgcRegister  *uc_regs;
    uint32_t         uc_reg_count;
    int              valid;
} evo_agc_pipeline_t;

int  evo_agc_runtime_init(int width, int height, int hdr);
void evo_agc_runtime_shutdown(void);

/* Block until every submitted command buffer has retired, or timeout_ms passes.
 * Used by shutdown, and by the soft close, which parks the app with the GPU
 * quiescent so the switcher can reap it without work in flight. */
void evo_agc_runtime_wait_idle(unsigned timeout_ms);
int  evo_agc_runtime_is_active(void);

void evo_agc_runtime_frame_begin(void);
void evo_agc_runtime_frame_end(void);
void evo_agc_runtime_present(void);
void evo_agc_runtime_set_player_mode(int is_player);
/* Mark the current backbuffer as carrying composited UI, so the next frame that
 * reuses it clears first instead of stacking OSD/subtitle pixels. */
void evo_agc_runtime_note_ui_drawn(void);

/* Whether the backbuffer about to be drawn already holds this video PTS. With
 * two scanout buffers, presenting without redrawing the quad shows the picture
 * from two presents ago; the render loop uses this to redraw a frame that is
 * slower than the panel into both buffers. Stamp with note_video_pts after the
 * blit, before the present. */
int  evo_agc_runtime_video_slot_stale(int64_t pts_us);
void evo_agc_runtime_note_video_pts(int64_t pts_us);

/* Fill a GPU-visible range with a 32-bit pattern using non-temporal stores, so
 * it needs no cache flush. Falls back to stores + clflush when the range is
 * not 16-byte aligned/sized. */
void evo_agc_runtime_stream_fill(void *dst, uint32_t value32, size_t bytes);

void evo_agc_runtime_bind_pipeline(int pipeline_id);
void evo_agc_runtime_set_scissor(int x, int y, int w, int h);
void evo_agc_runtime_set_blend(int blend_mode);

/* RmlUi clip masks, backed by the stencil buffer. Without these, border-radius
 * clipping and masked overlays silently do nothing - children of a rounded
 * container are not clipped to it. operation matches Rml::ClipMaskOperation:
 * 0 = Set, 1 = SetInverse, 2 = Intersect. Bracket the mask geometry with
 * _begin()/_end(); _set_clip_mask() toggles the test for normal drawing. */
/* 0 when the stencil clip-mask path is compiled out. Callers MUST skip drawing
 * the mask geometry entirely in that case: it is shape-only geometry that is
 * never meant to reach the colour buffer, so drawing it paints opaque
 * rectangles over the UI (RmlUi issues ~13 of them per frame). */
int  evo_agc_runtime_clip_mask_supported(void);
void evo_agc_runtime_set_clip_mask(int enable);
void evo_agc_runtime_clip_mask_begin(int operation);
void evo_agc_runtime_clip_mask_end(void);

/* clflush + mfence a range of CPU-written, GPU-read direct memory. Mandatory
 * before the GPU (shader texture-fetch, PM4 indirect-register DMA, or VideoOut
 * scanout) reads anything the CPU just wrote into it - direct memory here is
 * SCE_KERNEL_WB_ONION (write-back cached), so a fresh CPU write can sit in
 * L1/L2 indefinitely with nothing to force it out to the DRAM the GPU actually
 * reads. Matches the historical hardware-verified AGC present path (#27,
 * pp_agc.c's flush_gpu_data() - "Mandatory before every SubmitDcb"), which
 * this bare-metal rewrite omitted. No-op on NULL/zero-length. */
void evo_agc_runtime_cache_flush(const void *address, size_t bytes);

/* Copy the scanout buffer currently being DISPLAYED (the front buffer, i.e.
 * the one the last SetFlip handed to VideoOut) into a caller BGRA buffer -
 * the AGC equivalent of evo_gl_read_default_fb(). Without this the L3+R3
 * screenshot path captures gl_scratch, which an --agc build never renders
 * into, so every capture came back pure black. Reads LINEARLY: if the display
 * is actually interpreting the buffer as tiled, a capture taken through here
 * will look CORRECT while the panel looks scrambled - that difference is
 * itself the diagnosis. No-op when the runtime is not up. */
void evo_agc_runtime_read_scanout(uint32_t *bgra, int width, int height);

/* Probe `n` pixels from a fixed low-discrepancy spread across the front buffer
 * scanout into `rgb` (3 bytes each, R,G,B). Used by the codec sweep's colour
 * probe (evo_sweep_probe_colour) to test colour accuracy and detect matrix /
 * range / transfer mismatches. Returns the number of pixels probed. */
int evo_agc_probe_rgb(uint8_t *rgb, int n);

/* Mark the current frame as having real draw content. A frame that never calls
 * this is closed without being submitted or flipped, so it cannot blank the
 * screen between the UI's infrequent redraws. */
void evo_agc_runtime_note_draw(void);

/* Record that a draw was dropped: kind 0 = transient-ring allocation failed,
 * kind 1 = texture allocation/descriptor rejected. Both make UI content simply
 * not appear, with no error anywhere else. */
void evo_agc_runtime_note_drop(int kind);

/* User-SGPR layout of a compiled pipeline; zeroed counts mean "not valid". */
evo_agc_user_data_layout_t evo_agc_runtime_get_user_data_layout(int pipeline_id);

/* Compiled draw modifier of a pipeline. The blur pass draws the backdrop quad
 * with sceAgcDcbDrawIndex + the pipeline's modifier so the VS reads
 * gl_VertexIndex from the index buffer; 0 when the pipeline is not valid. */
uint64_t evo_agc_runtime_get_pipe_draw_modifier(int pipeline_id);

SceAgcCommandBuffer      *evo_agc_runtime_get_current_cb(void);
evo_agc_transient_ring_t *evo_agc_runtime_get_transient_ring(void);
uint32_t                  evo_agc_runtime_get_current_slot(void);
void                      evo_agc_runtime_get_size(int *width, int *height);
int                       evo_agc_runtime_is_display_hdr(void);
int                       evo_agc_runtime_get_display_dynamic_range(void);

/* Refresh rate control & 120 Hz output */
int                       evo_agc_runtime_supports_120hz(void);
int                       evo_agc_runtime_is_120hz(void);
int                       evo_agc_runtime_get_refresh_rate(void);
int                       evo_agc_runtime_set_120hz(int enable);

/*
 * Real HDR10 output. enable=1 re-registers the display buffers as
 * Bgr10A2Bt2100Pq (10:10:10:2, BT.2020, SMPTE ST.2084 PQ) - the TV switches
 * into HDR - and draws the video / UI with the *_PQ pipelines; enable=0 goes
 * back to 8-bit SDR. Call between frames (the loop does it before
 * frame_begin). Returns 0 on success, <0 if the display refused (it is then
 * left in SDR).
 */
int                       evo_agc_runtime_set_hdr_output(int enable);
int                       evo_agc_runtime_hdr_output_active(void);
/* color_trc of the last video frame presented (16 = PQ, 18 = HLG, else SDR),
 * -1 before any - whatever its bit depth. What the loop uses to decide
 * whether HDR10 is wanted. */
int                       evo_agc_runtime_last_video_trc(void);

/* Layer surfaces for RmlUi PushLayer / CompositeLayers (backdrop-filter: blur).

 *
 * Each layer is a full-canvas RGBA8 render target, allocated from the direct
 * memory carve and built with standard COMP_SWAP (memory = R,G,B,A bytes)
 * so the C++ render interface can sample it back with the rgba8 T# swizzle.
 * The scanout backbuffer uses COMP_SWAP=ALT (memory = B,G,R,A bytes) and
 * therefore requires the bgra8 T# swizzle for sampling.  This distinction
 * is critical and silent-on-failure: getting it wrong produces visually
 * identical textures with swapped red and blue, not a crash.
 *
 * The render target is switched by evo_agc_set_layer_target(); the blur pipe
 * and the copy pass draw through it.  Layers are cleaned to transparent black
 * on acquire (memset the scissor region + clflush, not the full surface) and
 * released when CompositeLayers finishes.  Pool exhaustion returns NULL and
 * the C++ side degrades gracefully: the UI draws, but the backdrop blur
 * simply does not appear. */
int                       evo_agc_has_layers(void);
/* Jelly5: whether acquiring a layer clears its scissored region on the CPU (default on). */
void                      evo_agc_layers_set_clear(int on);
int                       evo_agc_layer_acquire(evo_agc_layer_surface_t **out);
void                      evo_agc_layer_release(evo_agc_layer_surface_t *layer);
/* NULL = switch to the scanout backbuffer (the default render target for UI
 * drawing).  Builds SceAgcRegister colour-target registers internally;
 * the caller must emit the write through the DCB.  Flushes the new MRT
 * register block so the GPU sees it even when the flush in frame_begin
 * already happened. */
int                       evo_agc_set_layer_target(const evo_agc_layer_surface_t *layer);
/* Fill a surface descriptor for the active scanout backbuffer, for use by
 * the blur pipeline's source texture (the base layer is always the scanout
 * in non-layer drawing, and must be sampled with the bgra8 T# swizzle). */
void                      evo_agc_get_scanout_layer(evo_agc_layer_surface_t *out);
/* CB colour-buffer flush (event 45).  Mandatory between H and V passes of
 * the blur and between any two same-frame passes that read-then-write the
 * same surface. */
void                      evo_agc_flush_color_target(void);

/* Composite a premultiplied 0xAABBGGRR OSD buffer over the current frame.
 * `upload` = "the buffer changed since last call"; when 0 the previous upload is
 * redrawn. Called via evo_gl_composite_bgra() so main.c stays backend-agnostic. */
void evo_agc_composite_bgra(const uint32_t *fb, int w, int h, int upload);

/* Nuvio: composite a premultiplied 0xAABBGGRR overlay canvas (at most
 * 1920x1080) stretched over the whole display (bilinear) at `opacity` (0..1).
 * layer 0 = subtitles, 1 = controls; call 0 before 1. upload=0 redraws the
 * layer's last upload. */
void evo_agc_composite_overlay(int layer, const uint32_t *fb, int w, int h, int upload,
                               float opacity);

/* Nuvio: the whole backbuffer to opaque black, drawn on the GPU (call right
 * after frame_begin, before the video quad). */
void evo_agc_runtime_clear_black(void);

/* #103 video upscaler.
 *
 * Settings -> Playback & Video -> UPSCALING picks the requested mode; the
 * render loop pushes it here every frame (a plain store). What a frame
 * actually got can be less:
 *   - bypass: the source is not smaller than the image on the panel, it is
 *     10-bit/HDR (v1 is SDR 8-bit only), a pipeline is missing, or the scratch
 *     surfaces could not be allocated. Logged once per change of source/plan.
 *   - cap: the GPU went over budget while upscaling, so the runtime stepped
 *     AI -> Sharp -> Off for the rest of the session (toast once). Picking a
 *     mode again in Settings clears the cap.
 * Off is byte-for-byte the pre-#103 single pass. */
enum {
    EVO_AGC_UPSCALE_OFF = 0,
    EVO_AGC_UPSCALE_SHARP = 1,
    EVO_AGC_UPSCALE_AI = 2,
};
void        evo_agc_upscale_set_mode(int mode);
/* Which Anime4K network AI mode runs. AUTO = Large on a detected PS5 Pro,
 * Standard otherwise; STANDARD / LARGE / MAXIMUM are the Settings override
 * (the Pro probe cannot identify every Pro). Each steps down one network
 * (Maximum -> Large -> Standard) when its pipelines or scratch memory are
 * missing or it goes over the GPU budget. */
enum {
    EVO_AGC_UPNET_AUTO = 0,
    EVO_AGC_UPNET_STANDARD = 1,
    EVO_AGC_UPNET_LARGE = 2,
    EVO_AGC_UPNET_MAXIMUM = 3,       /* Anime4K UL - meant for a PS5 Pro */
};
void        evo_agc_upscale_set_network(int pref);
/* What the last video frame actually used: "Off", "Sharp", "AI (Standard)",
 * "AI (Large)",
 * with the bypass reason appended when the requested mode was not Off. */
const char *evo_agc_upscale_label(void);
/* -1, or the mode the runtime just downgraded to because of GPU time
 * (EVO_AGC_UPSCALE_AI means one AI network down: Maximum -> Large ->
 * Standard; evo_agc_upscale_label() names the new one). Reading it clears it, so the
 * caller toasts exactly once. */
int         evo_agc_upscale_take_downgrade(void);

/* Draw the video quad. Returns 0 when the quad was emitted (and the current
 * backbuffer stamped with pts_us), -1 when the frame was rejected. */
int  evo_agc_blit_yuv(const uint8_t *y,  int y_pitch,
                      const uint8_t *uv, int uv_pitch,
                      const uint8_t *u,  int u_pitch,
                      const uint8_t *v,  int v_pitch,
                      int coded_w, int coded_h,
                      int disp_w, int disp_h,
                      float pixel_aspect, int view_mode, int ten_bit, int color_trc,
                      int is_direct, int64_t pts_us);

/* 1 if that pipeline compiled and can be bound. */
int evo_agc_runtime_pipeline_valid(int pipeline_id);

/* Jelly5 PS VR2. The UI and the player draw for the TV as usual;
 * while a view is set, frame_end projects that picture per eye onto a curved
 * screen in a room into the headset's eye buffer, hands it to `submit` once
 * the GPU is done, and leaves the TV on its last flipped picture. */
typedef struct evo_agc_vr_view {
    int   buffer;          /* eye buffer to draw into */
    float q[2][4];         /* each eye's orientation in room space (x, y, z, w) */
    float tan[2][4];       /* each eye's tangents: left, right, up, down */
    float pos[3];          /* the head's position in room space (m), from where it was recentred */
} evo_agc_vr_view_t;
/* `count` eye buffers of (2 * eye_w) x eye_h RGBA8 in render-target tiling,
 * with each one's 32-byte T# for the Hmd2 layer. 0 on success. */
int  evo_agc_vr_targets(uint32_t eye_w, uint32_t eye_h, int count, uint32_t tsharp[][8]);
/* VR left (its buffers unregistered): its memory goes back a few frames on. */
void evo_agc_vr_release(void);
/* The frame being built; NULL leaves VR (TV flips resume). */
void evo_agc_vr_set_view(const evo_agc_vr_view_t *view);
/* The frame being built has no headset slot: it goes nowhere (not into an eye
 * buffer Hmd2 may still show, nor to the TV). */
void evo_agc_vr_drop_frame(void);
void evo_agc_vr_set_submit(void (*submit)(void));
/* cinema: 1 a film plays (big screen, lights down); stereo: 0 one picture,
 * 1 side by side, 2 over/under. -1 leaves a value as it is. */
void evo_agc_vr_set_scene(int cinema, int stereo);
/* The room lit by the picture's edges (ambilight), on by default. */
void evo_agc_vr_set_ambilight(int on);
void evo_agc_vr_set_dark_mode(int on);
/* How the screen is filtered: 0 sharp, 1 balanced (default), 2 steady. */
void evo_agc_vr_set_softness(int softness);
/* A film's screen width in degrees, and whether screens are curved. */
void evo_agc_vr_set_film_size(float degrees);
void evo_agc_vr_set_curved(int curved);
/* In the headset, in the player: after the film (before subtitles and menus)
 * is drawn, keep a copy of it and clear the TV picture to transparent, so
 * the menus are shown on their own, always in front. 0 when split. */
int  evo_agc_vr_capture_video(void);
/* 1 once this frame's film was taken apart (the TV picture is clear under the
 * menus: glass has nothing to blur). */
int  evo_agc_vr_video_split(void);
/* The player's controls are up: its menus move down under the picture. */
void evo_agc_vr_set_controls(int on);
/* Development: the next headset frame's left eye (quarter size, RGB) to cb,
 * which takes the malloc'd pixels over. */
void evo_agc_vr_request_shot(void (*cb)(uint8_t *rgb, int w, int h));
/* A film's projection: 0 a screen, 180 the front half of a sphere (VR180),
 * 360 all of it. */
void evo_agc_vr_set_projection(int degrees);
/* Stereo films with the eyes the other way round. */
void evo_agc_vr_set_swap(int swap);
void evo_agc_vr_get_format(int *projection, int *stereo, int *swap);
/* The playing picture's display aspect (where it sits in the TV picture). */
void evo_agc_vr_set_video_aspect(float aspect);
/* A part of the menus lifted towards the viewer this frame, in the UI's
 * 1920x1080 units: a card, a poster. depth in metres (eased with a little
 * bounce, per key), feather the soft edge in UI pixels, glow a halo of its
 * own colours behind it, below: the height under it that comes along (its
 * title) without a shadow. It is taken out of the page, so nothing of it
 * stays behind. Ignored outside the headset. */
void evo_agc_vr_lift(float x, float y, float w, float h, float below, float radius, float depth, float feather,
                     float opacity, unsigned key, int glow);
/* While the menus float (their background cleared this frame): that
 * background, halved (RGBA, tiled), for glass to blur. 0 when there is none. */
int  evo_agc_vr_backdrop(uint64_t *addr, uint32_t *w, uint32_t *h);
/* How big the UI's canvas is drawn in the panel: 1 on the TV; in the
 * headset's menus (4K) less, centred, so rows and art run on past its edges
 * and the headset shows the whole panel, wider. */
float evo_agc_vr_wide_scale(void);
/* A VR screen of its own: what it draws is not a picture on the TV's canvas
 * but objects in the room, each at its own depth (metres towards the viewer,
 * negative further away). Vertices are in panel units (0..1 the panel; past
 * it they run on round the viewer). tsharp: the texture's 8-dword T#. A part
 * lifted with evo_agc_vr_lift takes the lift's depth. 0 when kept. */
typedef struct evo_agc_vr_svtx { float x, y, u, v; uint32_t rgba; } evo_agc_vr_svtx_t;
int  evo_agc_vr_scene_add(const evo_agc_vr_svtx_t *v, int nv, const uint16_t *idx, int ni, const uint32_t tsharp[8],
                          int bilinear, float depth, int shadow);
/* The canvas cleared to transparent (a VR screen drew nothing on it). */
void evo_agc_vr_clear_page(void);
/* Mid-frame, once a screen's background is drawn (before its text): kept,
 * blurred, as the world far behind and around it, and the TV picture
 * cleared to transparent: the menus float in the room with no screen
 * around them. 1 when cleared (the caller leaves out its scrims). */
int  evo_agc_vr_capture_world(void);


#ifdef __cplusplus
}
#endif

#endif /* EVO_AGC_RUNTIME_H */
