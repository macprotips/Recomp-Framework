// MMDevice API for games that look up the default audio endpoint before starting XAudio2 (RT_F2_MMDEVICE). One active
// endpoint, whose audio session accepts notification callbacks and never calls them. The rest returns E_NOTIMPL.
#include "com32.h"
#include <stdlib.h>
#include <string.h>

#define E_NOTIMPL 0x80004001u
#define E_POINTER 0x80004003u
#define E_NOINTERFACE 0x80004002u
#define DEVICE_STATE_ACTIVE 1u
#define AudioSessionStateActive 1u

static const uint8_t IID_IAudioSessionManager[16] = {0xf1, 0x71, 0xa9, 0xbf, 0x5e, 0x4d, 0xbb, 0x40,
                                                     0x93, 0x5e, 0x96, 0x70, 0x39, 0xbf, 0xbe, 0xe4};

static uint32_t out_ok(CPU *c, int arg, uint32_t value) {   // write *M(arg) = value
    if (!M(arg))
        return E_POINTER;
    wr32(M(arg), value);
    return 0;
}
static void free_obj(ComObj *self) {
    free(self);
}

// IAudioSessionControl
static uint32_t s_GetState(CPU *c, ComObj *self, const ComMethod *m) {
    return out_ok(c, 1, AudioSessionStateActive);
}
static uint32_t s_ok(CPU *c, ComObj *self, const ComMethod *m) {
    return 0;
}
static const ComMethod session_methods[] = {
    COM_IUNKNOWN,
    {"GetState", 2, s_GetState, 0},
    {"GetDisplayName", 2, NULL, E_NOTIMPL},
    {"SetDisplayName", 3, s_ok, 0},
    {"GetIconPath", 2, NULL, E_NOTIMPL},
    {"SetIconPath", 3, s_ok, 0},
    {"GetGroupingParam", 2, NULL, E_NOTIMPL},
    {"SetGroupingParam", 3, s_ok, 0},
    {"RegisterAudioSessionNotification", 2, s_ok, 0},
    {"UnregisterAudioSessionNotification", 2, s_ok, 0},
};
static ComClass session_class = {"IAudioSessionControl", 12, session_methods, 0, free_obj};

// IAudioSessionManager
static uint32_t m_GetAudioSessionControl(CPU *c, ComObj *self, const ComMethod *m) {   // (guid, flags, out)
    return out_ok(c, 3, com_wrap(calloc(1, sizeof(ComObj)), &session_class));
}
static const ComMethod manager_methods[] = {
    COM_IUNKNOWN,
    {"GetAudioSessionControl", 4, m_GetAudioSessionControl, 0},
    {"GetSimpleAudioVolume", 4, NULL, E_NOTIMPL},
};
static ComClass manager_class = {"IAudioSessionManager", 5, manager_methods, 0, free_obj};

// IMMDevice
static uint32_t d_Activate(CPU *c, ComObj *self, const ComMethod *m) {   // (iid, clsctx, params, out)
    if (!M(4))
        return E_POINTER;
    wr32(M(4), 0);
    if (!M(1) || memcmp(G2H(M(1)), IID_IAudioSessionManager, 16)) {
        rt_log("[mmdevice] Activate: interface not supported");
        return E_NOINTERFACE;
    }
    wr32(M(4), com_wrap(calloc(1, sizeof(ComObj)), &manager_class));
    return 0;
}
static uint32_t d_GetState(CPU *c, ComObj *self, const ComMethod *m) {
    return out_ok(c, 1, DEVICE_STATE_ACTIVE);
}
static const ComMethod device_methods[] = {
    COM_IUNKNOWN,
    {"Activate", 5, d_Activate, 0},
    {"OpenPropertyStore", 3, NULL, E_NOTIMPL},
    {"GetId", 2, NULL, E_NOTIMPL},
    {"GetState", 2, d_GetState, 0},
};
static ComClass device_class = {"IMMDevice", 7, device_methods, 0, free_obj};

// IMMDeviceEnumerator
static uint32_t e_GetDefaultAudioEndpoint(CPU *c, ComObj *self, const ComMethod *m) {   // (flow, role, out)
    return out_ok(c, 3, com_wrap(calloc(1, sizeof(ComObj)), &device_class));
}
static const ComMethod enumerator_methods[] = {
    COM_IUNKNOWN,
    {"EnumAudioEndpoints", 4, NULL, E_NOTIMPL},
    {"GetDefaultAudioEndpoint", 4, e_GetDefaultAudioEndpoint, 0},
    {"GetDevice", 3, NULL, E_NOTIMPL},
    {"RegisterEndpointNotificationCallback", 2, s_ok, 0},
    {"UnregisterEndpointNotificationCallback", 2, s_ok, 0},
};
static ComClass enumerator_class = {"IMMDeviceEnumerator", 8, enumerator_methods, 0, free_obj};

uint32_t rt_mmdevice_create(void) {
    return com_wrap(calloc(1, sizeof(ComObj)), &enumerator_class);
}
