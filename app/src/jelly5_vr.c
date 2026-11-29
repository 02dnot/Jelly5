/*
 * Jelly5 - PS VR2 support. See jelly5_vr.h.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Module loading, the anchor check, the Hmd2 / VrTracker2 call sequence and
 * the layer layout are adapted from PS5VR's app/src/app_vr.c (Copyright (C)
 * 2026 Husam Osman, GPL-3.0-or-later, https://github.com/kavera001-dev/PS5VR).
 */
#include "jelly5_vr.h"

void gfx_set_vr(int on);   /* gfx_agc.cpp: the interface's VR look */

#include "evo_agc_runtime.h"
#include "evo_vr_audio.h"
#include "evo_boot_trace.h"

#include <math.h>
#include <stdlib.h>
#ifdef JELLY5_LOG_HOST
#include <arpa/inet.h>
#include <pthread.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int sceSysmoduleLoadModule(uint16_t id);
const char *sceKernelGetFsSandboxRandomWord(void);
int sceKernelLoadStartModule(const char *path, size_t argc, const void *argv, unsigned flags,
                             void *opt, int *res);
int sceKernelDlsym(int handle, const char *name, void **addr);
int sceKernelAllocateDirectMemory(int64_t start, int64_t end, size_t len, size_t align, int type,
                                  int64_t *offset);
int sceKernelMapDirectMemory(void **addr, size_t len, int prot, int flags, int64_t offset,
                             size_t align);
int sceKernelUsleep(unsigned usec);
uint64_t sceKernelGetProcessTime(void);

/* libSceVideoOut; on bus type 32 the port is Hmd2's VR output. */
typedef struct { void *data, *metadata, *reserved0, *reserved1; } vo_buffer_t;
typedef struct { uint8_t reserved[80]; } vo_attribute_t;
int sceVideoOutOpen(int user_id, int bus_type, int index, const void *param);
int sceVideoOutClose(int handle);
void sceVideoOutSetBufferAttribute2(void *attr, uint64_t format, uint32_t tiling, uint32_t width,
                                    uint32_t height, uint64_t option, uint32_t reserved0,
                                    uint64_t reserved1);
int sceVideoOutRegisterBuffers2(int handle, int set_index, int start_index, void *buffers,
                                int count, void *attr, int category, void *option);
int sceVideoOutUnregisterBuffers(int handle, int set_index);
int sceVideoOutSubmitFlip(int handle, int index, int flip_mode, int64_t flip_arg);
int sceVideoOutConfigureOutput(int handle, uint64_t mode, const void *options, const void *r0,
                               uint64_t r1);

typedef struct { const char *name; uint32_t offset; } export_sig_t;
typedef struct { uint32_t va; const char *text; } export_anchor_t;
#include "jelly5_vr_exports.h"

static int s_seen;   /* a PS VR2 was connected at some point this session */

#define COUNT(a) (sizeof(a) / sizeof *(a))
#define SYSMODULE_HMD2       0x12a
#define SYSMODULE_VRTRACKER2 0x12b
#define VR_MODE_120HZ        0x2000f
#define VR_QUEUE_FULL        ((int)0x8A72001A)
#define VO_BUSY              ((int)0x80290009)
#define FRAME_US             16667
#define EYE                  g.eye    /* per-eye buffer: 4096 (3 x 128 MB; ~22 px/deg in the centre, the
                                       * panel's own), else 3072 or 2048 when memory is short */
#define NUM_BUFFERS          3
#define OVERSCAN             1.15f

typedef struct { uint64_t size, align; } size_align_t;

static int (*sceHmd2Initialize)(const void *param);
static int (*sceHmd2Open)(int user_id, int type, int index, const void *param);
static int (*sceHmd2GetDeviceInformation)(void *info);
static int (*sceHmd2GetFieldOfViewWithoutHandle)(void *fov);
static size_align_t (*sceHmd2ReprojectionQueryBufferSizeAlign)(void);
static size_align_t (*sceHmd2ReprojectionQueryDisplayBufferSizeAlign)(void);
static int (*sceHmd2ReprojectionInitialize)(const void *param, const void *reserved);
static int (*sceHmd2ReprojectionEnableVrMode)(uint64_t mode);
static int (*sceHmd2ReprojectionDisableVrMode)(void);
static int (*sceHmd2ReprojectionBeginFrame)(uint64_t frame);
static int (*sceHmd2ReprojectionGetPredictedDisplayTime)(uint64_t frame, uint64_t *time);
static int (*sceHmd2ReprojectionSetParam)(uint32_t buffer, uint64_t frame, const void *param,
                                          const void *trace);
static int (*sceHmd2ReprojectionSetRenderConfig)(uint64_t half_rate, uint64_t r0, uint64_t r1);
static int (*sceHmd2Close)(int handle);
static int (*sceHmd2Terminate)(void);
static int (*sceVrTracker2QueryMemory)(const void *param, void *out);
static int (*sceVrTracker2Initialize)(const void *param);
static int (*sceVrTracker2RegisterDevice)(int type, int handle);
static int (*sceVrTracker2GetResult)(const void *param, void *result);
typedef struct { const char *name; void **slot; } slot_t;
#define S(n) {#n, (void **)&n}
static slot_t k_hmd2[] = {
    S(sceHmd2Initialize), S(sceHmd2Open), S(sceHmd2GetDeviceInformation),
    S(sceHmd2GetFieldOfViewWithoutHandle), S(sceHmd2ReprojectionQueryBufferSizeAlign),
    S(sceHmd2ReprojectionQueryDisplayBufferSizeAlign), S(sceHmd2ReprojectionInitialize),
    S(sceHmd2ReprojectionEnableVrMode), S(sceHmd2ReprojectionDisableVrMode),
    S(sceHmd2ReprojectionBeginFrame), S(sceHmd2ReprojectionGetPredictedDisplayTime),
    S(sceHmd2ReprojectionSetParam), S(sceHmd2ReprojectionSetRenderConfig), S(sceHmd2Close),
    S(sceHmd2Terminate),
};
static slot_t k_tracker[] = {
    S(sceVrTracker2QueryMemory), S(sceVrTracker2Initialize), S(sceVrTracker2RegisterDevice),
    S(sceVrTracker2GetResult),
};
#undef S

typedef struct {
    const char *fw;
    const export_sig_t *sigs;
    size_t n;
    const export_anchor_t *anchor;
} table_t;
static const table_t k_hmd2_tables[] = {
    {"11.60", k1160SceHmd2Exports, COUNT(k1160SceHmd2Exports), &k1160SceHmd2Anchor},
    {"13.60", k1360SceHmd2Exports, COUNT(k1360SceHmd2Exports), &k1360SceHmd2Anchor},
};
static const table_t k_tracker_tables[] = {
    {"11.60", k1160SceVrTracker2Exports, COUNT(k1160SceVrTracker2Exports), &k1160SceVrTracker2Anchor},
    {"13.60", k1360SceVrTracker2Exports, COUNT(k1360SceVrTracker2Exports), &k1360SceVrTracker2Anchor},
};

typedef struct {
    uint64_t size;
    char name[256];
    struct { uint64_t addr; uint32_t size; int32_t prot; } seg[4];
    uint32_t nseg;
    uint8_t fingerprint[20];
} module_info_t;
int sceKernelGetModuleInfo(int handle, module_info_t *info);

/* The module's lowest segment, if the anchor text sits at base + va in a
 * readable segment; else 0 (another build: its offsets must not be used). */
static uintptr_t anchored_base(const module_info_t *mi, const export_anchor_t *a)
{
    uintptr_t base = 0;
    for (unsigned i = 0; i < mi->nseg && i < 4; i++)
        if (!base || mi->seg[i].addr < base)
            base = (uintptr_t)mi->seg[i].addr;
    const uintptr_t want = base + a->va;
    const size_t len = strlen(a->text) + 1;
    for (unsigned i = 0; i < mi->nseg && i < 4; i++) {
        const uintptr_t lo = (uintptr_t)mi->seg[i].addr, hi = lo + mi->seg[i].size;
        if (want >= lo && want + len <= hi && (mi->seg[i].prot & 1))
            return memcmp((const void *)want, a->text, len) == 0 ? base : 0;
    }
    return 0;
}

/* libSceMbus: where the sound goes while the headset shows VR. Hmd2 sets 1
 * itself when it starts (the TV keeps the sound); 0 is taken as the TV
 * silent, the headset only. */
static int (*sceMbusSetHmd2SocialScreenAudioMode)(int mode);

static void tv_sound(int on)
{
    static int tried;
    if (!tried) {
        tried = 1;
        const char *word = sceKernelGetFsSandboxRandomWord();
        char path[128];
        snprintf(path, sizeof path, "/%s/common/lib/libSceMbus.sprx", word ? word : "");
        int res = 0;
        int h = sceKernelLoadStartModule(path, 0, NULL, 0, NULL, &res);
        if (h < 0)
            h = sceKernelLoadStartModule("libSceMbus.sprx", 0, NULL, 0, NULL, &res);
        void *fn = NULL;
        const int r1 = h >= 0 ? sceKernelDlsym(h, "sceMbusSetHmd2SocialScreenAudioMode", &fn) : -1;
        if (!fn && h >= 0) {   /* not handed out by name either: this firmware's offset */
            module_info_t mi;
            memset(&mi, 0, sizeof mi);
            mi.size = sizeof mi;
            if (sceKernelGetModuleInfo(h, &mi) == 0 && strcmp(mi.name, "libSceMbus.sprx") == 0) {
                const uintptr_t base = anchored_base(&mi, &k1160SceMbusAnchor);
                if (base)
                    fn = (void *)(base + k1160SceMbusExports[0].offset);
                evo_bt("vr: libSceMbus %s the 11.60 table", base ? "matches" : "does not match");
            }
        }
        sceMbusSetHmd2SocialScreenAudioMode = (int (*)(int))fn;
        evo_bt("vr: libSceMbus handle 0x%x, social screen audio %s (by name 0x%08x)", h,
               fn ? "found" : "missing", r1);
    }
    if (sceMbusSetHmd2SocialScreenAudioMode) {
        const int rc = sceMbusSetHmd2SocialScreenAudioMode(on ? 1 : 0);
        evo_bt("vr: TV sound %s -> 0x%08x", on ? "on" : "off", rc);
    }
}

/* Loads `lib` and fills its slots, by name where the library allows it, else
 * from the table whose anchor matches. The table's firmware, or NULL. */
static const char *bind_lib(uint16_t sysmodule, const char *lib, slot_t *slots, size_t n,
                            const table_t *tables, size_t nt)
{
    const int rc = sceSysmoduleLoadModule(sysmodule);
    const char *word = sceKernelGetFsSandboxRandomWord();
    if (!word) {
        evo_bt("vr: no sandbox word");
        return NULL;
    }
    char path[128], file[64];
    snprintf(file, sizeof file, "%s.sprx", lib);
    snprintf(path, sizeof path, "/%s/common/lib/%s", word, file);
    int res = 0;
    const int h = sceKernelLoadStartModule(path, 0, NULL, 0, NULL, &res);
    evo_bt("vr: sysmodule 0x%x -> 0x%08x, %s handle 0x%x", sysmodule, rc, lib, h);
    if (h < 0)
        return NULL;
    size_t by_name = 0;
    for (size_t i = 0; i < n; i++)
        if (sceKernelDlsym(h, slots[i].name, slots[i].slot) == 0 && *slots[i].slot)
            by_name++;
        else
            *slots[i].slot = NULL;
    if (by_name == n)
        return "dlsym";
    module_info_t mi;
    memset(&mi, 0, sizeof mi);
    mi.size = sizeof mi;
    if (sceKernelGetModuleInfo(h, &mi) != 0 || strcmp(mi.name, file) != 0) {
        evo_bt("vr: no module info for %s (name '%s')", lib, mi.name);
        return NULL;
    }
    for (size_t t = 0; t < nt; t++) {
        const uintptr_t base = anchored_base(&mi, tables[t].anchor);
        if (!base)
            continue;
        size_t found = 0;
        for (size_t i = 0; i < n; i++) {
            if (*slots[i].slot) {
                found++;
                continue;
            }
            for (size_t j = 0; j < tables[t].n; j++)
                if (!strcmp(tables[t].sigs[j].name, slots[i].name)) {
                    *slots[i].slot = (void *)(base + tables[t].sigs[j].offset);
                    found++;
                    break;
                }
            if (!*slots[i].slot)
                evo_bt("vr: %s has no %s", tables[t].fw, slots[i].name);
        }
        evo_bt("vr: %s matches the %s table (%zu by name)", lib, tables[t].fw, by_name);
        return found == n ? tables[t].fw : NULL;
    }
    evo_bt("vr: %s matches no export table; segments %u", lib, mi.nseg);
    return NULL;
}

static void *direct_alloc(size_t size, size_t align)
{
    size = (size + 0xffff) & ~(size_t)0xffff;
    int64_t off = 0;
    void *va = NULL;
    if (sceKernelAllocateDirectMemory(0, (int64_t)16 << 30, size, align, 12 /* WB_ONION */, &off) != 0 ||
        sceKernelMapDirectMemory(&va, size, 0x33, 0, off, align) != 0) {
        evo_bt("vr: direct alloc 0x%zx failed", size);
        return NULL;
    }
    memset(va, 0, size);
    return va;
}

/* ---- state ---------------------------------------------------------------- */
typedef struct { void *layers; uint32_t count; uint32_t pad; } layer_set_t;

static struct {
    int user;
    int bound, bind_failed;
    int loaded, failed;       /* Hmd2 open, tracker and reprojection up */
    int hmd;
    float fov[4];
    int active;
    int vh;
    uint8_t layers[NUM_BUFFERS][0x130] __attribute__((aligned(16)));
    layer_set_t sets[NUM_BUFFERS];
    uint64_t frame, next_begin, t;
    int buf, frame_open;
    float yaw_q[4];
    float pd[3], qd[4];
    float p0[3];               /* where the head was when last recentred (tracker space) */
    int have_p0;
    unsigned submits, errors;
    /* R3 */
    uint32_t eye;
    int worn, worn_changed;    /* the headset on the head (polled twice a second) */
    int present;               /* a headset connected, as last seen (probe, setup) */
    uint64_t worn_checked;
    int r3_down, r3_fired;
    uint64_t r3_t0;
} g = { .vh = -1, .yaw_q = {0, 0, 0, 1} };

/* What the app shows: the last event, and why a start failed. */
static int s_event;
static char s_why[96];
static void why(const char *fmt, int rc)
{
    snprintf(s_why, sizeof s_why, fmt, rc);
    evo_bt("vr: start failed: %s", s_why);
}

int jelly5_vr_take_event(const char **reason)
{
    const int e = s_event;
    s_event = 0;
    if (reason)
        *reason = s_why;
    return e;
}

static int bind_all(void)
{
    if (g.bound)
        return 0;
    if (g.bind_failed)
        return -1;
    g.bind_failed = 1;
    if (!bind_lib(SYSMODULE_HMD2, "libSceHmd2", k_hmd2, COUNT(k_hmd2), k_hmd2_tables,
                  COUNT(k_hmd2_tables)) ||
        !bind_lib(SYSMODULE_VRTRACKER2, "libSceVrTracker2", k_tracker, COUNT(k_tracker),
                  k_tracker_tables, COUNT(k_tracker_tables)))
        return -1;
    g.bound = 1;
    g.bind_failed = 0;
    return 0;
}

int jelly5_vr_probe(int user_id, jelly5_vr_probe_result *out)
{
    static int done;
    static jelly5_vr_probe_result r;
    if (!done) {
        done = 1;
        g.user = user_id;
        memset(&r, 0, sizeof r);
        r.init_rc = r.open_rc = -1;
        if (bind_all() == 0) {
            r.loaded = 1;
            r.table = "bound";
            uint8_t init[16] = {0};
            r.init_rc = sceHmd2Initialize(init);
            if (r.init_rc == 0) {
                float fov[16] = {0};
                const int frc = sceHmd2GetFieldOfViewWithoutHandle(fov);
                if (frc == 0)
                    memcpy(r.fov, fov, sizeof r.fov);
                r.open_rc = sceHmd2Open(user_id, 0, 0, NULL);
                uint8_t info[64] = {0};
                const int irc = sceHmd2GetDeviceInformation(info);
                if (irc == 0) {
                    memcpy(&r.status, info, sizeof r.status);
                    r.worn = info[20];
                    r.lens_mm = info[21];
                }
                g.present = r.open_rc >= 0 && irc == 0 && r.status == 0;
                if (g.present)
                    s_seen = 1;
                const int crc = r.open_rc >= 0 ? sceHmd2Close(r.open_rc) : 0;
                const int trc = sceHmd2Terminate();
                evo_bt("vr: probe: init 0x%08x fov 0x%08x (%.3f %.3f %.3f %.3f) open 0x%08x "
                       "info 0x%08x status %u worn %d lens %d mm close 0x%08x term 0x%08x",
                       r.init_rc, frc, (double)r.fov[0], (double)r.fov[1], (double)r.fov[2],
                       (double)r.fov[3], r.open_rc, irc, r.status, r.worn, r.lens_mm, crc, trc);
            } else {
                evo_bt("vr: probe: sceHmd2Initialize -> 0x%08x", r.init_rc);
            }
        }
    }
    if (out)
        *out = r;
    return r.open_rc >= 0 ? 0 : -1;
}

/* Hmd2 + tracker + reprojection, once per process. */
/* A setup that failed after Hmd2 was initialised (and opened): all of it
 * closed again, so a later try starts clean. The direct memory and a tracker
 * that came up are kept for that try. */
static int setup_failed(int opened)
{
    if (opened)
        sceHmd2Close(g.hmd);
    sceHmd2Terminate();
    g.hmd = -1;
    g.failed = 0;
    return -1;
}

static int setup(void)
{
    static void *twork, *work, *disp;   /* allocated once, reused by a later try */
    static int tracker_up;
    if (g.loaded)
        return 0;
    if (g.failed)
        return -1;
    g.failed = 1;
    if (bind_all() != 0) {
        why("libSceHmd2/libSceVrTracker2 not bound (%d)", 0);
        return -1;
    }
    uint8_t init[16] = {0};
    int rc = sceHmd2Initialize(init);
    evo_bt("vr: sceHmd2Initialize -> 0x%08x", rc);
    if (rc != 0) {
        why("sceHmd2Initialize 0x%08x", rc);
        g.failed = 0;   /* (a later try may find it ready) */
        return -1;
    }
    float fov[16] = {0};
    rc = sceHmd2GetFieldOfViewWithoutHandle(fov);
    memcpy(g.fov, fov, sizeof g.fov);
    evo_bt("vr: FOV rc 0x%08x out %.4f in %.4f top %.4f bottom %.4f", rc, (double)fov[0],
           (double)fov[1], (double)fov[2], (double)fov[3]);
    if (rc != 0 || g.fov[0] <= 0.0f || g.fov[2] <= 0.0f) {
        why("field of view 0x%08x", rc);
        return setup_failed(0);
    }
    g.hmd = sceHmd2Open(g.user, 0, 0, NULL);
    uint8_t info[64] = {0};
    rc = sceHmd2GetDeviceInformation(info);
    evo_bt("vr: sceHmd2Open -> 0x%08x; device status %u worn %u lens %u mm", g.hmd,
           *(uint32_t *)info, info[20], info[21]);
    if (g.hmd < 0) {
        why("sceHmd2Open 0x%08x", g.hmd);
        return setup_failed(0);
    }
    if (*(uint32_t *)info != 0) {
        if (g.present)
            why("no headset connected (status %d)", (int)*(uint32_t *)info);
        g.present = 0;
        sceHmd2Close(g.hmd);
        sceHmd2Terminate();
        g.failed = 0;        /* plug it in and try again */
        return -1;
    }

    uint32_t qparam[8] = {0x20, 0};
    uint32_t qout[8] = {0};
    if (!tracker_up && sceVrTracker2QueryMemory(qparam, qout) != 0) {
        why("tracker memory %d", 0);
        return setup_failed(1);
    }
    if (!tracker_up && !twork)
        twork = direct_alloc(qout[1], qout[2] > 0x10000 ? qout[2] : 0x10000);
    if (!tracker_up && !twork) {
        why("tracker memory %d", 1);
        return setup_failed(1);
    }
    uint8_t ip[0x48];
    memset(ip, 0, sizeof ip);
    *(uint32_t *)(ip + 0x00) = 0x48;
    *(int32_t *)(ip + 0x08) = 700;
    *(int32_t *)(ip + 0x0c) = 700;
    *(uint64_t *)(ip + 0x10) = 0x1f00;
    *(uint64_t *)(ip + 0x18) = 0x1f00;
    *(void **)(ip + 0x20) = twork;
    *(uint32_t *)(ip + 0x28) = qout[1];
    *(uint32_t *)(ip + 0x2c) = qout[2];
    rc = tracker_up ? 0 : sceVrTracker2Initialize(ip);
    if (rc == 0)
        tracker_up = 1;
    const int rc2 = rc == 0 ? sceVrTracker2RegisterDevice(0, g.hmd) : -1;
    evo_bt("vr: tracker memory 0x%x, init 0x%08x register 0x%08x", qout[1], rc, rc2);
    if (rc != 0 || rc2 != 0) {
        why("tracker 0x%08x", rc ? rc : rc2);
        return setup_failed(1);
    }

    const size_align_t wb = sceHmd2ReprojectionQueryBufferSizeAlign();
    const size_align_t db = sceHmd2ReprojectionQueryDisplayBufferSizeAlign();
    if (!work)
        work = direct_alloc(wb.size, 0x10000);
    if (!disp)
        disp = direct_alloc(db.size, 0x10000);
    evo_bt("vr: reprojection memory 0x%lx + 0x%lx", (unsigned long)wb.size, (unsigned long)db.size);
    if (!work || !disp) {
        why("reprojection memory %d", 0);
        return setup_failed(1);
    }
    uint8_t rp[72];
    memset(rp, 0, sizeof rp);
    *(void **)(rp + 0x00) = work;
    *(void **)(rp + 0x08) = disp;
    *(uint32_t *)(rp + 0x10) = 256;
    *(int32_t *)(rp + 0x14) = 0x1f00;
    *(uint32_t *)(rp + 0x18) = 1;
    rc = sceHmd2ReprojectionInitialize(rp, NULL);
    evo_bt("vr: sceHmd2ReprojectionInitialize -> 0x%08x", rc);
    if (rc != 0) {
        why("reprojection 0x%08x", rc);
        return setup_failed(1);
    }
    g.loaded = 1;
    g.failed = 0;
    g.present = 1;
    s_seen = 1;
    return 0;
}

/* Tracker pose at `time`: device position + quat, eye quats (x,y,z,w). */
static int pose(uint64_t time, float dp[3], float dq[4], float lq[4], float rq[4])
{
    static uint8_t res[0x400];
    uint8_t gp[0x20];
    memset(gp, 0, sizeof gp);
    *(uint32_t *)(gp + 0x00) = 0x20;
    *(int32_t *)(gp + 0x04) = g.hmd;
    *(uint64_t *)(gp + 0x10) = time;
    memset(res, 0, sizeof res);
    if (sceVrTracker2GetResult(gp, res) != 0)
        return 0;
    memcpy(dp, res + 0x60, 12);
    memcpy(dq, res + 0x70, 16);
    if (lq)
        memcpy(lq, res + 0xb0, 16);
    if (rq)
        memcpy(rq, res + 0xf0, 16);
    return *(uint32_t *)(res + 4) != 0;
}

static void qmul(const float a[4], const float b[4], float o[4])
{
    const float r[4] = {
        a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
        a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
        a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
        a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2],
    };
    memcpy(o, r, sizeof r);
}

#ifdef JELLY5_LOG_HOST
/* Development builds: headset frames to the Mac (scripts receive them on
 * 5557 as "J5SHOT w h label\n" and raw RGB): when R3 recentres, a moment
 * after the buttons go quiet or the screen changes, and every 20 s. Sent from
 * a thread of their own, so the headset never waits on the network. */
typedef struct { uint8_t *rgb; int w, h; char label[48]; } shot_job_t;
static char s_shot_label[48] = "menus";
static uint64_t s_shot_due, s_shot_quiet;

static void *shot_send(void *arg)
{
    shot_job_t *j = (shot_job_t *)arg;
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s >= 0) {
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_port = htons(5557);
        inet_pton(AF_INET, JELLY5_LOG_HOST, &a.sin_addr);
        if (connect(s, (struct sockaddr *)&a, sizeof a) == 0) {
            char head[96];
            const int n = snprintf(head, sizeof head, "J5SHOT %d %d %s\n", j->w, j->h, j->label);
            send(s, head, (size_t)n, 0);
            size_t left = (size_t)j->w * (size_t)j->h * 3u;
            const uint8_t *p = j->rgb;
            while (left) {
                const ssize_t k = send(s, p, left > 65536 ? 65536 : left, 0);
                if (k <= 0)
                    break;
                p += k;
                left -= (size_t)k;
            }
            evo_bt("vr: headset frame %dx%d sent (%s, %s)", j->w, j->h, j->label, left ? "cut short" : "whole");
        }
        close(s);
    }
    free(j->rgb);
    free(j);
    return NULL;
}

/* Takes rgb (malloc'd) over. */
static void send_shot(uint8_t *rgb, int w, int h)
{
    shot_job_t *j = (shot_job_t *)calloc(1, sizeof *j);
    if (!j) {
        free(rgb);
        return;
    }
    j->rgb = rgb, j->w = w, j->h = h;
    snprintf(j->label, sizeof j->label, "%s", s_shot_label);
    for (char *c = j->label; *c; c++)
        if (*c == ' ' || *c == '(' || *c == ')')
            *c = '_';
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &at, shot_send, j) != 0)
        shot_send(j);
    pthread_attr_destroy(&at);
}

/* Once a frame while active. */
static void shot_tick(uint64_t now)
{
    if (s_shot_quiet && now >= s_shot_quiet) {
        s_shot_quiet = 0;
        s_shot_due = now;
    }
    if (!s_shot_due)
        s_shot_due = now + 3000000;
    if (now >= s_shot_due) {
        evo_agc_vr_request_shot(send_shot);
        s_shot_due = now + 20000000;
    }
}
#endif

void jelly5_vr_shot_label(const char *label)
{
#ifdef JELLY5_LOG_HOST
    if (!label || !strncmp(label, s_shot_label, sizeof s_shot_label - 1))
        return;
    snprintf(s_shot_label, sizeof s_shot_label, "%s", label);
    s_shot_quiet = sceKernelGetProcessTime() + 1500000;   /* once it has drawn in */
#else
    (void)label;
#endif
}

void jelly5_vr_recenter(void)
{
#ifdef JELLY5_LOG_HOST
    evo_agc_vr_request_shot(send_shot);
#endif
    if (!g.loaded)
        return;
    float dp[3], dq[4];
    if (!pose(0, dp, dq, NULL, NULL))
        return;
    memcpy(g.p0, dp, sizeof g.p0);   /* leaning is measured from here */
    g.have_p0 = 1;
    const float x = dq[0], y = dq[1], z = dq[2], w = dq[3];
    /* the head's forward (R * -z) and up (R * y) in tracker space */
    const float fx = -(2 * (x * z + y * w)), fy = -(2 * (y * z - x * w)), fz = -(1 - 2 * (x * x + y * y));
    const float uy = 1 - 2 * (x * x + z * z);
    const float pitch = asinf(fy < -1 ? -1 : fy > 1 ? 1 : fy) * 57.29578f;
    if (fabsf(pitch) > 25.0f || uy < 0.906f) {
        /* Lying down, reclined or on one side: the room turns to the head as it
         * is now, so the screen is where the eyes look, upright to them. */
        g.yaw_q[0] = -x;
        g.yaw_q[1] = -y;
        g.yaw_q[2] = -z;
        g.yaw_q[3] = w;
        evo_bt("vr: recentred to the head (pitch %.0f deg, up %.2f)", (double)pitch, (double)uy);
        return;
    }
    /* Sitting up: only the heading, the screen stays level. */
    const float a = atan2f(fx, -fz);
    g.yaw_q[0] = 0.0f;
    g.yaw_q[1] = sinf(a * 0.5f);
    g.yaw_q[2] = 0.0f;
    g.yaw_q[3] = cosf(a * 0.5f);
    evo_bt("vr: recentred, yaw %.1f deg", (double)(a * 57.29578f));
}

/* Hmd2 SetParam + flip, called by the engine once the frame's GPU work is done. */
static void submit(void)
{
    if (!g.frame_open)
        return;
    g.frame_open = 0;
    static uint8_t lp[0x148] __attribute__((aligned(16)));
    struct { void *layers; int32_t count; int32_t pad; void *ext; } param = {lp, 1, 0, NULL};
    const uint32_t tw = 2 * EYE, th = EYE;
    const float tl[4] = {g.fov[0] * OVERSCAN, g.fov[1] * OVERSCAN, g.fov[2] * OVERSCAN, g.fov[3] * OVERSCAN};
    const float tr[4] = {tl[1], tl[0], tl[2], tl[3]};
    memset(lp, 0, sizeof lp);
    uint32_t *u = (uint32_t *)lp;
    u[0x00 / 4] = 0x10;
    u[0x08 / 4] = tw, u[0x0c / 4] = th, u[0x10 / 4] = tw, u[0x14 / 4] = th;
    u[0x18 / 4] = 0x92, u[0x1c / 4] = 0x00fff000, u[0x20 / 4] = 0x05500000;   /* sampler */
    u[0x28 / 4] = EYE, u[0x2c / 4] = EYE;                                       /* left half */
    u[0x38 / 4] = EYE, u[0x3c / 4] = EYE, u[0x40 / 4] = EYE;                   /* right half */
    memcpy(lp + 0x48, tl, 16);
    memcpy(lp + 0x58, tr, 16);
    memcpy(lp + 0x68, g.pd, 12);
    memcpy(lp + 0x74, g.qd, 16);
    *(uint64_t *)(lp + 0x88) = g.t;
    *(uint64_t *)(lp + 0x90) = g.frame;
    u[0x98 / 4] = 100;
    u[0xa0 / 4] = EYE, u[0xa4 / 4] = EYE, u[0xa8 / 4] = EYE, u[0xac / 4] = EYE;
    const int r1 = sceHmd2ReprojectionSetParam((uint32_t)g.buf, g.frame, &param, NULL);
    const int r2 = sceVideoOutSubmitFlip(g.vh, g.buf, 2, (int64_t)g.frame);
    if ((r1 || r2) && g.errors++ < 20)
        evo_bt("vr: frame %lu setparam 0x%08x flip 0x%08x", (unsigned long)g.frame, r1, r2);
    if (g.submits++ % 900 == 0)
        evo_bt("vr: frame %lu submitted (buf %d)", (unsigned long)g.frame, g.buf);
    g.buf = (g.buf + 1) % NUM_BUFFERS;
}

int jelly5_vr_active(void)
{
    return g.active;
}

int jelly5_vr_start(void)
{
    if (g.active)
        return 0;
    if (setup() != 0) {
        evo_bt("vr: headset setup failed");
        return -1;
    }
    uint32_t tsharp[NUM_BUFFERS][8];
    static const uint32_t k_eyes[] = {4096, 3072, 2048};
    int got = -1;
    for (size_t i = 0; i < COUNT(k_eyes) && got < 0; i++) {
        g.eye = k_eyes[i];
        if (evo_agc_vr_targets(EYE, EYE, NUM_BUFFERS, tsharp) == 0)
            got = (int)i;
        else
            evo_bt("vr: no room for %u px eye buffers", g.eye);
    }
    if (got < 0) {
        why("eye buffers (memory) %d", 0);
        evo_agc_vr_release();
        return -1;
    }
    int rc = sceHmd2ReprojectionEnableVrMode(VR_MODE_120HZ);
    if (rc != 0) {   /* (going on, the TV would go dark and quiet with nothing in the headset) */
        evo_bt("vr: EnableVrMode -> 0x%08x", rc);
        why("VR mode 0x%08x", rc);
        evo_agc_vr_release();
        return -1;
    }
    g.vh = sceVideoOutOpen(0xff, 32, 0, NULL);
    evo_bt("vr: EnableVrMode -> 0x%08x, VR port 0x%08x", rc, g.vh);
    if (g.vh < 0) {
        why("VR output 0x%08x", g.vh);
        sceHmd2ReprojectionDisableVrMode();
        evo_agc_vr_release();
        return -1;
    }
    vo_buffer_t bufs[NUM_BUFFERS];
    memset(bufs, 0, sizeof bufs);
    memset(g.layers, 0, sizeof g.layers);
    for (int b = 0; b < NUM_BUFFERS; b++) {
        *(uint32_t *)g.layers[b] = 0x10;                 /* the same texture for both eyes */
        memcpy(g.layers[b] + 0x04, tsharp[b], 32);
        memcpy(g.layers[b] + 0x24, tsharp[b], 32);
        g.sets[b].layers = g.layers[b];
        g.sets[b].count = 1;
        bufs[b].data = &g.sets[b];
    }
    vo_attribute_t attr;
    memset(&attr, 0, sizeof attr);
    sceVideoOutSetBufferAttribute2(&attr, 0x8000000000000000ull, 0, 2 * EYE, EYE, 0, 0, 0);
    rc = sceVideoOutRegisterBuffers2(g.vh, 0, 0, bufs, NUM_BUFFERS, &attr, 0x10, NULL);
    evo_bt("vr: RegisterBuffers2 -> 0x%08x", rc);
    if (rc == 0) {
        const int c1 = sceVideoOutConfigureOutput(g.vh, VR_MODE_120HZ, NULL, NULL, 0);
        const int c2 = sceHmd2ReprojectionSetRenderConfig(1, 0, 0);
        evo_bt("vr: 120 Hz output 0x%08x, half-rate render config 0x%08x", c1, c2);
    }
    if (rc != 0) {
        why("RegisterBuffers2 0x%08x", rc);
        sceVideoOutClose(g.vh);
        g.vh = -1;
        sceHmd2ReprojectionDisableVrMode();
        evo_agc_vr_release();
        return -1;
    }
    g.buf = 0;
    g.errors = 0;
    g.worn = 1;   /* (a change just polled stays to be taken: the player plays on what it paused) */
    g.frame_open = 0;
    g.next_begin = 0;
    /* No recentring here: the tracker's first poses are a stale default (yaw ~91);
     * its forward is where the system's own VR screens sit. */
    evo_agc_vr_set_submit(submit);
    g.active = 1;
    g.have_p0 = 0;
    tv_sound(0);
    gfx_set_vr(1);
    evo_bt("vr: started, eye %u px", EYE);
    return 0;
}

void jelly5_vr_stop(void)
{
    if (!g.active)
        return;
    g.active = 0;
    g.frame_open = 0;
    evo_agc_vr_set_view(NULL);
    {
        static const float ahead[4] = {0, 0, 0, 1};
        evo_vr_audio_set_head(ahead, 0);   /* (a film's sound from the front again) */
    }
    tv_sound(1);
    gfx_set_vr(0);
    /* Leave VR mode first: the reprojection keeps sampling the last buffer. */
    const int rc3 = sceHmd2ReprojectionDisableVrMode();
    int rc = 0;
    for (int i = 0; i < 50; i++) {
        rc = sceVideoOutUnregisterBuffers(g.vh, 0);
        if (rc != VO_BUSY)
            break;
        sceKernelUsleep(10000);
    }
    const int rc2 = sceVideoOutClose(g.vh);
    g.vh = -1;
    evo_agc_vr_release();   /* the eye buffers' memory back, once the GPU is done with them */
    evo_bt("vr: stopped after %u frames (unregister 0x%08x close 0x%08x disable 0x%08x)", g.submits,
           rc, rc2, rc3);
}

static void wait_slot(void)
{
    uint64_t now = sceKernelGetProcessTime();
    if (g.next_begin > now && g.next_begin - now <= FRAME_US) {
        sceKernelUsleep((unsigned)(g.next_begin - now));
        now = g.next_begin;
    }
    g.next_begin = (g.next_begin && now < g.next_begin + FRAME_US) ? g.next_begin + FRAME_US
                                                                   : now + FRAME_US;
}

int jelly5_vr_seen(void)
{
    return s_seen;
}

int jelly5_vr_reason_kind(const char *reason, const char **code)
{
    if (code)
        *code = reason ? strstr(reason, "0x") : NULL;
    if (!reason)
        return 0;
    if (strstr(reason, "no headset"))
        return 1;
    if (strstr(reason, "memory"))
        return 2;
    return 0;
}

int jelly5_vr_take_worn_change(int *worn)
{
    if (worn)
        *worn = g.worn;
    const int c = g.worn_changed;
    g.worn_changed = 0;
    return c;
}

/* Twice a second: is the headset on the head? */
static void poll_worn(void)
{
    const uint64_t now = sceKernelGetProcessTime();
    if (now - g.worn_checked < 500000)
        return;
    g.worn_checked = now;
    uint8_t info[64] = {0};
    if (sceHmd2GetDeviceInformation(info) != 0)
        return;
    const int w = info[20] != 0;
    if (w != g.worn) {
        g.worn = w;
        g.worn_changed = 1;
        evo_bt("vr: headset %s", w ? "put on" : "taken off");
    }
}

/* Headset on: into VR; off: back to the TV. The headset is kept open (not
 * in VR mode) to see it go on: set up when one is connected, retried every
 * 5 s otherwise. A start by hand with the headset off ends when it is seen
 * off. */
void jelly5_vr_auto(int enabled)
{
    static uint64_t next_try;
    static int prev = -1;
    if (!enabled) {
        prev = -1;
        return;
    }
    if (!g.loaded) {
        const uint64_t now = sceKernelGetProcessTime();
        if (now < next_try)
            return;
        next_try = now + 15000000;   /* a headset plugged in later (cheap enough every 15 s) */
        if (setup() != 0)
            return;
        g.worn = 0;
        g.worn_checked = 0;
        prev = -1;
    }
    poll_worn();
    if (prev == g.worn)
        return;
    const int first = prev < 0;
    prev = g.worn;
    if (g.worn && !g.active) {
        s_event = jelly5_vr_start() == 0 ? 1 : 3;
    } else if (!g.worn && g.active && !first) {
        jelly5_vr_stop();
        s_event = 2;
    }
}

void jelly5_vr_begin_frame(void)
{
    if (!g.active)
        return;
#ifdef JELLY5_LOG_HOST
    shot_tick(sceKernelGetProcessTime());
#endif
    poll_worn();
    wait_slot();
    if (g.frame_open)       /* the last frame was never submitted: reuse it */
        return;
    const uint64_t frame = g.frame + 1;
    int rc = sceHmd2ReprojectionBeginFrame(frame);
    for (int tries = 0; rc == VR_QUEUE_FULL && tries < 40; tries++) {
        sceKernelUsleep(1000);
        rc = sceHmd2ReprojectionBeginFrame(frame);
    }
    if (rc != 0) {
        if (g.errors++ < 20)
            evo_bt("vr: BeginFrame(%lu) -> 0x%08x", (unsigned long)frame, rc);
        evo_agc_vr_drop_frame();   /* not into the buffer the headset may still show */
        return;
    }
    g.frame = frame;
    g.t = 0;
    sceHmd2ReprojectionGetPredictedDisplayTime(frame, &g.t);
    float lq[4] = {0, 0, 0, 1}, rq[4] = {0, 0, 0, 1};
    g.qd[0] = g.qd[1] = g.qd[2] = 0.0f;
    g.qd[3] = 1.0f;
    g.pd[0] = g.pd[1] = g.pd[2] = 0.0f;
    const int tracked = pose(g.t, g.pd, g.qd, lq, rq);
    {   /* the sound's speakers stay round the screen as the head turns */
        float head[4];
        qmul(g.yaw_q, g.qd, head);
        evo_vr_audio_set_head(head, tracked);
    }

    evo_agc_vr_view_t v;
    memset(&v, 0, sizeof v);
    v.buffer = g.buf;
    qmul(g.yaw_q, lq, v.q[0]);
    qmul(g.yaw_q, rq, v.q[1]);
    for (int i = 0; i < 4; i++)
        v.tan[0][i] = v.tan[1][i] = g.fov[i] * OVERSCAN;
    v.tan[1][0] = g.fov[1] * OVERSCAN;     /* right eye: in to the left, out to the right */
    v.tan[1][1] = g.fov[0] * OVERSCAN;
    /* 6DoF: the head's movement since it was recentred, turned as the room is,
     * so leaning moves the eyes and the screen and room stay put. Kept within
     * 0.7 m (a tracking glitch never throws the room away). */
    if (g.pd[0] != 0.0f || g.pd[1] != 0.0f || g.pd[2] != 0.0f) {
        if (!g.have_p0) {
            memcpy(g.p0, g.pd, sizeof g.p0);
            g.have_p0 = 1;
        }
        const float t[3] = {g.pd[0] - g.p0[0], g.pd[1] - g.p0[1], g.pd[2] - g.p0[2]};
        const float x = g.yaw_q[0], y = g.yaw_q[1], z = g.yaw_q[2], w = g.yaw_q[3];
        const float tx = 2 * (y * t[2] - z * t[1]), ty = 2 * (z * t[0] - x * t[2]), tz = 2 * (x * t[1] - y * t[0]);
        float p[3] = {t[0] + w * tx + (y * tz - z * ty), t[1] + w * ty + (z * tx - x * tz),
                      t[2] + w * tz + (x * ty - y * tx)};
        const float len = sqrtf(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
        if (len > 0.7f)
            for (int k = 0; k < 3; k++)
                p[k] *= 0.7f / len;
        memcpy(v.pos, p, sizeof p);
    }
    evo_agc_vr_set_view(&v);
    g.frame_open = 1;
}

/* -- the PS VR2 Sense controllers ---------------------------------------------
 * As PS5VR opens them (from Horizon): scePadOpen(user, 3 = left / 4 = right),
 * each registered with the tracker (device 2 the left, 1 the right; 0 is the
 * headset). scePadVrControllerReadState: 0x68 bytes, +0 the buttons in
 * scePad's bits, +4 the stick (x, y; 128 the centre), +0x40 connected. */
int scePadOpen(int user_id, int type, int index, void *param);
int scePadVrControllerReadState(int handle, void *state);

static struct {
    int handle[2];
    int opened;
    uint32_t logged[2];
    int logs;
    int was[2];
    uint64_t tried;     /* when the pads were last tried */
    int fails[2];       /* (only the first failures are logged) */
} s_ctl = {{-1, -1}, 0, {0, 0}, 0, {0, 0}, 0, {0, 0}};

/* The Sense controllers' pads: opened once each; one that could not be (not
 * yet switched on) is tried again every few seconds. */
static void controllers_open(void)
{
    if (!g.loaded || (s_ctl.handle[0] >= 0 && s_ctl.handle[1] >= 0))
        return;
    const uint64_t now = sceKernelGetProcessTime();
    if (s_ctl.opened && now - s_ctl.tried < 3000000)
        return;
    s_ctl.opened = 1;
    s_ctl.tried = now;
    for (int side = 0; side < 2; side++) {
        if (s_ctl.handle[side] >= 0)
            continue;
        s_ctl.handle[side] = scePadOpen(g.user, side ? 4 : 3, 0, NULL);
        const int rc = s_ctl.handle[side] >= 0 ? sceVrTracker2RegisterDevice(side ? 1 : 2, s_ctl.handle[side]) : -1;
        if (s_ctl.handle[side] >= 0 || s_ctl.fails[side]++ < 2)
            evo_bt("vr: %s Sense controller pad 0x%x, tracker 0x%08x", side ? "right" : "left", s_ctl.handle[side], rc);
    }
}

int jelly5_vr_controllers(uint32_t *buttons, uint8_t sticks[4])
{
    *buttons = 0;
    sticks[0] = sticks[1] = sticks[2] = sticks[3] = 128;
    if (!g.loaded)
        return 0;
    controllers_open();
    int any = 0;
    for (int side = 0; side < 2; side++) {
        if (s_ctl.handle[side] < 0)
            continue;
        uint8_t st[0x68] __attribute__((aligned(8)));
        memset(st, 0, sizeof st);
        const int rc = scePadVrControllerReadState(s_ctl.handle[side], st);
        const int on = rc == 0 && st[0x40];
        if (on != s_ctl.was[side]) {
            s_ctl.was[side] = on;
            evo_bt("vr: %s Sense controller %s (rc 0x%08x)", side ? "right" : "left", on ? "connected" : "gone", rc);
        }
        if (!on)
            continue;
        any = 1;
        uint32_t b;
        memcpy(&b, st, 4);
        *buttons |= b;
        sticks[2 * side] = st[4];
        sticks[2 * side + 1] = st[5];
        if (b != s_ctl.logged[side] && s_ctl.logs < 300) {   /* the layout, while it is new to us */
            s_ctl.logs++;
            s_ctl.logged[side] = b;
            evo_bt("vr: %s Sense buttons %08x stick %02x %02x", side ? "right" : "left", b, st[4], st[5]);
        }
    }
    return any;
}

void jelly5_vr_input(uint32_t *pressed, uint32_t held)
{
    const uint32_t R3 = 0x00000004u;   /* NUVIO_BTN_R3 */
    const uint64_t now = sceKernelGetProcessTime();
#ifdef JELLY5_LOG_HOST
    if (g.active && (held & ~R3))   /* moving about: a shot once it settles */
        s_shot_quiet = now + 1200000;
#endif
    if (held & R3) {
        if (!g.r3_down) {
            g.r3_down = 1;
            g.r3_fired = 0;
            g.r3_t0 = now;
        } else if (!g.r3_fired && now - g.r3_t0 >= 800000) {
            g.r3_fired = 1;
            /* no PS VR2 here (a quiet look, in case one was plugged in since):
             * R3 held by mistake does nothing */
            if (!g.active && !g.present && setup() != 0) {
                if (pressed)
                    *pressed &= ~R3;
                return;
            }
            if (g.active) {
                jelly5_vr_stop();
                s_event = 2;
            } else if (jelly5_vr_start() == 0) {
                s_event = 1;
            } else {
                s_event = 3;
            }
        }
    } else if (g.r3_down) {
        g.r3_down = 0;
        if (!g.r3_fired && g.active)
            jelly5_vr_recenter();
    }
    if (pressed)
        *pressed &= ~R3;
}

void jelly5_vr_set_cinema(int on)
{
    evo_agc_vr_set_scene(on, -1);
}

void jelly5_vr_set_stereo(int layout)
{
    evo_agc_vr_set_scene(-1, layout);
}

int jelly5_vr_stereo_of(const char *s)
{
    if (!s)
        return 0;
    if (strstr(s, "SideBySide"))
        return 1;
    if (strstr(s, "TopAndBottom"))
        return 2;
    return 0;
}

int jelly5_vr_projection_of(const char *name)
{
    if (!name)
        return 0;
    char low[512];
    size_t n = 0;
    for (; name[n] && n + 1 < sizeof low; n++)
        low[n] = (char)((name[n] >= 'A' && name[n] <= 'Z') ? name[n] + 32 : name[n]);
    low[n] = 0;
    static const char *const k360[] = {"vr360", "360\xc2\xb0", "_360_", ".360.", "360x180", "360 vr", "360vr"};
    static const char *const k180[] = {"vr180", "180\xc2\xb0", "_180_", ".180.", "180x180", "180 vr", "180vr", "180 3d"};
    for (size_t i = 0; i < sizeof k360 / sizeof *k360; i++)
        if (strstr(low, k360[i]))
            return 360;
    for (size_t i = 0; i < sizeof k180 / sizeof *k180; i++)
        if (strstr(low, k180[i]))
            return 180;
    return 0;
}
