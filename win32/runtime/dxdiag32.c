// DxDiag's IDxDiagProvider / IDxDiagContainer, for hardware probes (RT_F2_DXDIAG). The tree holds the DirectX version,
// the main display, one sound device and drive C:. Containers are found by name, dotted paths included.
#include "com32.h"
#include "host/screen.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/mount.h>

#define E_INVALIDARG 0x80070057u
#define DXDIAG_E_INSUFFICIENT_BUFFER 0x8007007Au
#define VT_BSTR 8
#define VT_UI4 19
#define MAX_PROPS 8
#define MAX_CHILDREN 4

typedef struct {
    const char *name;
    const char *text;    // VT_BSTR when set
    uint32_t number;     // else VT_UI4
} Prop;
typedef struct Node {
    const char *name;
    Prop props[MAX_PROPS];
    struct Node *children[MAX_CHILDREN];
} Node;

static Node root = {"DxDiag_Root"};
static Node system_info = {"DxDiag_SystemInfo"};
static Node display_devices = {"DxDiag_DisplayDevices"};
static Node display0 = {"0"};
static Node direct_sound = {"DxDiag_DirectSound"};
static Node sound_devices = {"DxDiag_SoundDevices"};
static Node sound0 = {"0"};
static Node logical_disks = {"DxDiag_LogicalDisks"};
static Node disk0 = {"0"};

static void build_tree(void) {
    static int built;
    if (built)
        return;
    built = 1;
    root.children[0] = &system_info;
    root.children[1] = &display_devices;
    root.children[2] = &direct_sound;
    root.children[3] = &logical_disks;

    system_info.props[0] = (Prop){"dwDirectXVersionMajor", NULL, 9};
    system_info.props[1] = (Prop){"dwDirectXVersionMinor", NULL, 0};
    system_info.props[2] = (Prop){"szDirectXVersionLetter", "c", 0};

    HostScreen screen = {0};
    if (host_screens(&screen, 1) < 1) {
        screen.backing_width = 1920;
        screen.backing_height = 1080;
    }
    display_devices.children[0] = &display0;
    display0.props[0] = (Prop){"szDescription", "Apple GPU", 0};
    display0.props[1] = (Prop){"dwWidth", NULL, (uint32_t)screen.backing_width};
    display0.props[2] = (Prop){"dwHeight", NULL, (uint32_t)screen.backing_height};
    display0.props[3] = (Prop){"dwBpp", NULL, 32};
    display0.props[4] = (Prop){"dwRefreshRate", NULL, 60};
    // ponytail: fixed 4 GB; use Metal's recommendedMaxWorkingSetSize if a probe needs the real figure
    display0.props[5] = (Prop){"szDisplayMemoryEnglish", "4096 MB", 0};

    direct_sound.children[0] = &sound_devices;
    sound_devices.children[0] = &sound0;
    sound0.props[0] = (Prop){"szDescription", "Mac audio output", 0};
    sound0.props[1] = (Prop){"szHardwareID", "HDAUDIO\\FUNC_01&VEN_106B&DEV_0000", 0};

    static char free_space[24], max_space[24];
    struct statfs fs;
    uint64_t free_bytes = 0, total_bytes = 0;
    if (!statfs(".", &fs)) {
        free_bytes = (uint64_t)fs.f_bavail * fs.f_bsize;
        total_bytes = (uint64_t)fs.f_blocks * fs.f_bsize;
    }
    snprintf(free_space, sizeof free_space, "%llu", (unsigned long long)free_bytes);
    snprintf(max_space, sizeof max_space, "%llu", (unsigned long long)total_bytes);
    logical_disks.children[0] = &disk0;
    disk0.props[0] = (Prop){"szDriveLetter", "C:", 0};
    disk0.props[1] = (Prop){"szFreeSpace", free_space, 0};
    disk0.props[2] = (Prop){"szMaxSpace", max_space, 0};
    disk0.props[3] = (Prop){"szFileSystem", "NTFS", 0};
    disk0.props[4] = (Prop){"szPNPDeviceID", "", 0};
}

static int child_count(const Node *node) {
    int count = 0;
    while (count < MAX_CHILDREN && node->children[count])
        count++;
    return count;
}
static int prop_count(const Node *node) {
    int count = 0;
    while (count < MAX_PROPS && node->props[count].name)
        count++;
    return count;
}
// a child by name or dotted path, else NULL
static Node *find_child(Node *node, const char *path) {
    while (node && *path) {
        const char *dot = strchr(path, '.');
        size_t length = dot ? (size_t)(dot - path) : strlen(path);
        Node *found = NULL;
        for (int i = 0; i < child_count(node); i++)
            if (strlen(node->children[i]->name) == length && !strncasecmp(node->children[i]->name, path, length))
                found = node->children[i];
        node = found;
        path = dot ? dot + 1 : path + length;
    }
    return node;
}
// an ASCII name into the guest's (buffer, count of WCHARs)
static uint32_t put_name(const char *name, uint32_t buffer, uint32_t capacity) {
    size_t length = strlen(name);
    if (!buffer || capacity < length + 1)
        return DXDIAG_E_INSUFFICIENT_BUFFER;
    for (size_t i = 0; i <= length; i++)
        wr16(buffer + 2 * (uint32_t)i, (uint8_t)name[i]);
    return 0;
}
static uint32_t new_bstr(const char *text) {   // ASCII text
    size_t length = strlen(text);
    uint32_t block = gmalloc((uint32_t)(length * 2 + 6));   // byte length, characters, terminator
    wr32(block, (uint32_t)(length * 2));
    for (size_t i = 0; i <= length; i++)
        wr16(block + 4 + 2 * (uint32_t)i, (uint8_t)text[i]);
    return block + 4;
}

typedef struct {
    ComObj base;
    Node *node;
} Container;
static uint32_t container_wrap(Node *node);

static uint32_t c_GetNumberOfChildContainers(CPU *c, ComObj *self, const ComMethod *m) {
    if (!M(1))
        return E_INVALIDARG;
    wr32(M(1), (uint32_t)child_count(((Container *)self)->node));
    return 0;
}
static uint32_t c_EnumChildContainerNames(CPU *c, ComObj *self, const ComMethod *m) {
    Node *node = ((Container *)self)->node;
    if (M(1) >= (uint32_t)child_count(node))
        return E_INVALIDARG;
    return put_name(node->children[M(1)]->name, M(2), M(3));
}
static uint32_t c_GetChildContainer(CPU *c, ComObj *self, const ComMethod *m) {
    char path[256];
    if (!M(1) || !M(2))
        return E_INVALIDARG;
    w_to_utf8(WSTR(1), path, sizeof path);
    Node *child = find_child(((Container *)self)->node, path);
    wr32(M(2), child ? container_wrap(child) : 0);
    return child ? 0 : E_INVALIDARG;
}
static uint32_t c_GetNumberOfProps(CPU *c, ComObj *self, const ComMethod *m) {
    if (!M(1))
        return E_INVALIDARG;
    wr32(M(1), (uint32_t)prop_count(((Container *)self)->node));
    return 0;
}
static uint32_t c_EnumPropNames(CPU *c, ComObj *self, const ComMethod *m) {
    Node *node = ((Container *)self)->node;
    if (M(1) >= (uint32_t)prop_count(node))
        return E_INVALIDARG;
    return put_name(node->props[M(1)].name, M(2), M(3));
}
static uint32_t c_GetProp(CPU *c, ComObj *self, const ComMethod *m) {   // (name, VARIANT *)
    char name[128];
    if (!M(1) || !M(2))
        return E_INVALIDARG;
    w_to_utf8(WSTR(1), name, sizeof name);
    Node *node = ((Container *)self)->node;
    for (int i = 0; i < prop_count(node); i++) {
        const Prop *prop = &node->props[i];
        if (strcasecmp(prop->name, name))
            continue;
        uint32_t variant = M(2);
        memset(G2H(variant), 0, 16);
        wr16(variant, prop->text ? VT_BSTR : VT_UI4);
        wr32(variant + 8, prop->text ? new_bstr(prop->text) : prop->number);
        return 0;
    }
    rt_log("[dxdiag] %s.%s: no such property", node->name, name);
    return E_INVALIDARG;
}
static const ComMethod container_methods[] = {
    COM_IUNKNOWN,
    {"GetNumberOfChildContainers", 2, c_GetNumberOfChildContainers, 0},
    {"EnumChildContainerNames", 4, c_EnumChildContainerNames, 0},
    {"GetChildContainer", 3, c_GetChildContainer, 0},
    {"GetNumberOfProps", 2, c_GetNumberOfProps, 0},
    {"EnumPropNames", 4, c_EnumPropNames, 0},
    {"GetProp", 3, c_GetProp, 0},
};
static void container_destroy(ComObj *self) {
    free(self);
}
static ComClass container_class = {"IDxDiagContainer", 9, container_methods, 0, container_destroy};
static uint32_t container_wrap(Node *node) {
    Container *container = calloc(1, sizeof *container);
    container->node = node;
    return com_wrap(&container->base, &container_class);
}

static uint32_t p_Initialize(CPU *c, ComObj *self, const ComMethod *m) {
    build_tree();
    return 0;
}
static uint32_t p_GetRootContainer(CPU *c, ComObj *self, const ComMethod *m) {
    if (!M(1))
        return E_INVALIDARG;
    build_tree();
    wr32(M(1), container_wrap(&root));
    return 0;
}
static const ComMethod provider_methods[] = {
    COM_IUNKNOWN,
    {"Initialize", 2, p_Initialize, 0},
    {"GetRootContainer", 2, p_GetRootContainer, 0},
};
static ComClass provider_class = {"IDxDiagProvider", 5, provider_methods, 0, container_destroy};

uint32_t rt_dxdiag_create(void) {
    ComObj *provider = calloc(1, sizeof *provider);
    return com_wrap(provider, &provider_class);
}
