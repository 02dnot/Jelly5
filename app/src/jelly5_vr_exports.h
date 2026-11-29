/*
 * Jelly5 - PS VR2 export tables.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Offsets of the libSceHmd2 / libSceVrTracker2 / libSceVrHand entry points
 * the libraries do not hand to sceKernelDlsym, per firmware. Each table has
 * an anchor string that must sit at its offset in the loaded library, so a
 * table for another build is never used. The 13.60 table is PS5VR's
 * (Copyright (C) 2026 Husam Osman, GPL-3.0-or-later); the 11.60 one was read
 * from an 11.60 console's decrypted libraries the same way.
 */
#pragma once

/* 11.60 */
static const export_sig_t k1160SceHmd2Exports[] = {
  {"sceHmd2Initialize", 0x2a0c0},
  {"sceHmd2Terminate", 0x2a160},
  {"sceHmd2Open", 0x2a190},
  {"sceHmd2Close", 0x2a330},
  {"sceHmd2GetDeviceInformation", 0x2a5e0},
  {"sceHmd2GetFieldOfViewWithoutHandle", 0x27360},
  {"sceHmd2ReprojectionQueryBufferSizeAlign", 0x21340},
  {"sceHmd2ReprojectionQueryDisplayBufferSizeAlign", 0x213c0},
  {"sceHmd2ReprojectionInitialize", 0x21480},
  {"sceHmd2ReprojectionTerminate", 0x21870},
  {"sceHmd2ReprojectionEnableVrMode", 0x21980},
  {"sceHmd2ReprojectionDisableVrMode", 0x21a10},
  {"sceHmd2ReprojectionBeginFrame", 0x21b50},
  {"sceHmd2ReprojectionGetPredictedDisplayTime", 0x21b60},
  {"sceHmd2ReprojectionSetRenderConfig", 0x21bb0},
  {"sceHmd2ReprojectionGetMirroringWorkMemorySizeAlign", 0x21c30},
  {"sceHmd2ReprojectionGetMirroringDisplayBufferSizeAlign", 0x21c40},
  {"sceHmd2ReprojectionEnableMirroring", 0x21c50},
  {"sceHmd2ReprojectionDisableMirroring", 0x21cd0},
  {"sceHmd2ReprojectionSetMirroringOption", 0x21d40},
  {"sceHmd2ReprojectionSetParam", 0x21b90},
  {"sceHmd2InternalImageOpenBySlot", 0x2fb60},
  {"sceHmd2InternalLedDetectorOpenBySlot", 0x2f180},
  {"sceHmd2GazeGetResult", 0x34f50},
  {"sceHmd2SetVibration", 0x2a850},
  {"sceHmd2InternalGazeStart", 0x315a0},
  {"sceHmd2InternalGazeStop", 0x315c0},
};
static const export_anchor_t k1160SceHmd2Anchor = {0x136ab2, "Not Initialized"};
static const export_sig_t k1160SceVrTracker2Exports[] = {
  {"sceVrTracker2QueryMemory", 0xe0},
  {"sceVrTracker2Initialize", 0x230},
  {"sceVrTracker2Finalize", 0x1100},
  {"sceVrTracker2RegisterDevice", 0x11a0},
  {"sceVrTracker2UnregisterDevice", 0x1390},
  {"sceVrTracker2GetResult", 0x2860},
};
static const export_anchor_t k1160SceVrTracker2Anchor = {0x11ae8d, "MININLIERS-FOR-MULTICAMSTRICTGRAVITYBOOT"};
static const export_sig_t k1160SceVrHandExports[] = {
  {"sceVrHandInitialize", 0x17750},
  {"sceVrHandFinalize", 0x18420},
  {"sceVrHandStart", 0x18620},
  {"sceVrHandStop", 0x18590},
  {"sceVrHandGetResult", 0x186e0},
};
static const export_anchor_t k1160SceVrHandAnchor = {0x172fc0, "cropResizeAndRotateImg_d2.cpp"};
static const export_sig_t k1160SceSystemServiceExports[] = {
  {"sceShellCoreUtilExitApp", 0x10aa0},
};
static const export_anchor_t k1160SceSystemServiceAnchor = {0x38a6c, "setting is disabled"};

/* 13.60 (PS5VR) */
static const export_sig_t k1360SceHmd2Exports[] = {
  {"sceHmd2Initialize", 0x2a670},
  {"sceHmd2Terminate", 0x2a710},
  {"sceHmd2Open", 0x2a740},
  {"sceHmd2Close", 0x2a8e0},
  {"sceHmd2GetDeviceInformation", 0x2ab90},
  {"sceHmd2GetFieldOfViewWithoutHandle", 0x27940},
  {"sceHmd2ReprojectionQueryBufferSizeAlign", 0x218c0},
  {"sceHmd2ReprojectionQueryDisplayBufferSizeAlign", 0x21940},
  {"sceHmd2ReprojectionInitialize", 0x21a00},
  {"sceHmd2ReprojectionTerminate", 0x21df0},
  {"sceHmd2ReprojectionEnableVrMode", 0x21f00},
  {"sceHmd2ReprojectionDisableVrMode", 0x21f90},
  {"sceHmd2ReprojectionBeginFrame", 0x220d0},
  {"sceHmd2ReprojectionGetPredictedDisplayTime", 0x220e0},
  {"sceHmd2ReprojectionSetRenderConfig", 0x22130},
  {"sceHmd2ReprojectionGetMirroringWorkMemorySizeAlign", 0x221b0},
  {"sceHmd2ReprojectionGetMirroringDisplayBufferSizeAlign", 0x221c0},
  {"sceHmd2ReprojectionEnableMirroring", 0x221d0},
  {"sceHmd2ReprojectionDisableMirroring", 0x22250},
  {"sceHmd2ReprojectionSetMirroringOption", 0x222c0},
  {"sceHmd2ReprojectionSetParam", 0x22110},
  {"sceHmd2InternalImageOpenBySlot", 0x30120},
  {"sceHmd2InternalLedDetectorOpenBySlot", 0x2f740},
  {"sceHmd2GazeGetResult", 0x35510},
  {"sceHmd2SetVibration", 0x2ae00},
  {"sceHmd2InternalGazeStart", 0x31b60},
  {"sceHmd2InternalGazeStop", 0x31b80},
};
static const export_anchor_t k1360SceHmd2Anchor = {0x7c686, "Not Initialized"};
static const export_sig_t k1360SceVrTracker2Exports[] = {
  {"sceVrTracker2QueryMemory", 0xe0},
  {"sceVrTracker2Initialize", 0x230},
  {"sceVrTracker2Finalize", 0x1140},
  {"sceVrTracker2RegisterDevice", 0x11e0},
  {"sceVrTracker2UnregisterDevice", 0x13d0},
  {"sceVrTracker2GetResult", 0x2890},
};
static const export_anchor_t k1360SceVrTracker2Anchor = {0x1225e5, "MININLIERS-FOR-MULTICAMSTRICTGRAVITYBOOT"};
static const export_sig_t k1360SceVrHandExports[] = {
  {"sceVrHandInitialize", 0x197c0},
  {"sceVrHandFinalize", 0x1a540},
  {"sceVrHandStart", 0x1a750},
  {"sceVrHandStop", 0x1a6c0},
  {"sceVrHandGetResult", 0x1a9a0},
};
static const export_anchor_t k1360SceVrHandAnchor = {0xb84e0, "handPose_%02d"};
static const export_sig_t k1360SceSystemServiceExports[] = {
  {"sceShellCoreUtilExitApp", 0x10ab0},
};
static const export_anchor_t k1360SceSystemServiceAnchor = {0x38d8c, "setting is disabled"};

/* libSceMbus (11.60 only so far): where the sound goes while VR is on. */
static const export_sig_t k1160SceMbusExports[] = {
  {"sceMbusSetHmd2SocialScreenAudioMode", 0x5690},
};
static const export_anchor_t k1160SceMbusAnchor = {0xae79, "REMOTE_CONTROL"};
