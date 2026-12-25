// Libraries a game of the period links but can run without, answered the way a machine without them (or with
// the feature off) would: movies that don't open, images that don't load, no crash reporting, shaders that don't
// compile at run time. Every function here has its real argument count, so stdcall callers' stacks stay balanced.
// Libraries only one game links are in runtime/optional/ (FW_OPTIONAL in win32.mk).
#include "rt32.h"

// ---- Bink video (stdcall): no movie opens, so the game skips them ----
SHIM(binkw32__BinkOpen_8, 2) {
    return 0;
}
SHIM(binkw32__BinkClose_4, 1) {
    return 0;
}
SHIM(binkw32__BinkDoFrameAsyncWait_8, 2) {
    return 1;
}
SHIM(binkw32__BinkDoFrameAsync_12, 3) {
    return 0;
}
SHIM(binkw32__BinkGetFrameBuffersInfo_8, 2) {
    return 0;
}
SHIM(binkw32__BinkGetRects_8, 2) {
    return 0;
}
SHIM(binkw32__BinkGoto_12, 3) {
    return 0;
}
SHIM(binkw32__BinkNextFrame_4, 1) {
    return 0;
}
SHIM(binkw32__BinkPause_8, 2) {
    return 0;
}
SHIM(binkw32__BinkRegisterFrameBuffers_8, 2) {
    return 0;
}
SHIM(binkw32__BinkSetSoundTrack_8, 2) {
    return 0;
}
SHIM(binkw32__BinkShouldSkip_4, 1) {
    return 0;
}
SHIM(binkw32__BinkStartAsyncThread_8, 2) {
    return 1;   // the game treats a failure here as fatal
}
SHIM(binkw32__BinkWait_4, 1) {
    return 0;
}

// ---- GDI+ (stdcall, Status codes; GdiplusStartup is in misc.c): no image file opens ----
SHIM(gdiplus_GdipCreateBitmapFromFile, 2) {
    if (ARG(1))
        wr32(ARG(1), 0);
    return 10;   // FileNotFound
}
SHIM(gdiplus_GdipCreateBitmapFromStream, 2) {   // (IStream *, GpBitmap **): no decoder yet
    if (ARG(1))
        wr32(ARG(1), 0);
    return 1;   // GenericError
}
SHIM(gdiplus_GdipCloneImage, 2) {
    if (ARG(1))
        wr32(ARG(1), 0);
    return 2;
}
SHIM(gdiplus_GdipCreateHBITMAPFromBitmap, 3) {
    if (ARG(1))
        wr32(ARG(1), 0);
    return 2;
}
SHIM(gdiplus_GdipDisposeImage, 1) {
    return 0;
}
SHIM(gdiplus_GdipGetImageWidth, 2) {
    if (ARG(1))
        wr32(ARG(1), 0);
    return 2;
}
SHIM(gdiplus_GdipGetImageHeight, 2) {
    if (ARG(1))
        wr32(ARG(1), 0);
    return 2;
}
SHIM(gdiplus_GdipAlloc, 1) {
    return gmalloc(ARG(0) ? ARG(0) : 1);
}
SHIM(gdiplus_GdipFree, 1) {
    gfree(ARG(0));
    return 0;
}

// ---- dbghelp (stdcall): no symbols, no minidumps ----
SHIM(dbghelp_SymGetOptions, 0) {
    return 0;
}
SHIM(dbghelp_SymSetOptions, 1) {
    return ARG(0);
}
SHIM(dbghelp_SymInitialize, 3) {
    return 0;
}
SHIM(dbghelp_SymSetSearchPath, 2) {
    return 0;
}
SHIM(dbghelp_SymLoadModule64, 7) {
    return 0;
}
SHIM(dbghelp_SymGetModuleInfo64, 4) {
    return 0;
}
SHIM(dbghelp_SymGetModuleBase64, 3) {
    return 0;
}
SHIM(dbghelp_SymFunctionTableAccess64, 3) {
    return 0;
}
SHIM(dbghelp_SymGetSymFromAddr64, 5) {
    return 0;
}
SHIM(dbghelp_SymGetLineFromAddr64, 5) {
    return 0;
}
SHIM(dbghelp_StackWalk64, 9) {
    return 0;
}
SHIM(dbghelp_MiniDumpWriteDump, 7) {
    return 0;
}
SHIM(faultrep_ReportFault, 2) {
    return 0;
}

// ---- D3DX / D3DCompiler: shaders come precompiled; compiling at run time fails ----
SHIM(d3dx9_43_D3DXCheckVersion, 2) {
    return 1;
}
SHIM(d3dx9_43_D3DXDebugMute, 1) {
    return 0;
}
SHIM(d3dx9_43_D3DXCompileShader, 10) {
    if (ARG(8))
        wr32(ARG(8), 0);
    if (ARG(7))
        wr32(ARG(7), 0);
    return 0x80004005u;
}
SHIM(d3dx9_43_D3DXDisassembleShader, 4) {
    if (ARG(3))
        wr32(ARG(3), 0);
    return 0x80004005u;
}
SHIM(d3dx9_43_D3DXPreprocessShader, 6) {
    if (ARG(4))
        wr32(ARG(4), 0);
    if (ARG(5))
        wr32(ARG(5), 0);
    return 0x80004005u;
}
SHIM(d3dx11_43_D3DX11CheckVersion, 2) {
    return 1;
}
SHIM(d3dcompiler_43_D3DCompile, 11) {
    if (ARG(9))
        wr32(ARG(9), 0);
    if (ARG(10))
        wr32(ARG(10), 0);
    return 0x80004005u;
}
SHIM(d3dcompiler_43_D3DPreprocess, 7) {
    if (ARG(5))
        wr32(ARG(5), 0);
    if (ARG(6))
        wr32(ARG(6), 0);
    return 0x80004005u;
}
SHIM(d3dcompiler_43_D3DReflect, 4) {
    if (ARG(3))
        wr32(ARG(3), 0);
    return 0x80004005u;
}
SHIM(d3d9_D3DPERF_BeginEvent, 2) {
    return 0;
}
SHIM(d3d9_D3DPERF_EndEvent, 0) {
    return 0;
}

// ---- GDI drawing the game does for its own windows (splash, browser surfaces): accepted, nothing drawn ----
WEAK_SHIM(gdi32_CreateDIBSection, 6) {
    if (ARG(3))
        wr32(ARG(3), 0);
    return 0;
}
WEAK_SHIM(gdi32_CreatePen, 3) {
    return 0x30001;
}
WEAK_SHIM(gdi32_CreateSolidBrush, 1) {
    return 0x30002;
}
WEAK_SHIM(gdi32_CreateRectRgn, 4) {
    return 0x30003;
}
WEAK_SHIM(gdi32_GdiFlush, 0) {
    return 1;
}
WEAK_SHIM(gdi32_LineTo, 3) {
    return 1;
}
WEAK_SHIM(gdi32_MoveToEx, 4) {
    if (ARG(3)) {
        wr32(ARG(3), 0);
        wr32(ARG(3) + 4, 0);
    }
    return 1;
}
SHIM(gdi32_OffsetViewportOrgEx, 4) {
    return 1;
}
SHIM(gdi32_SetViewportOrgEx, 4) {
    return 1;
}
WEAK_SHIM(gdi32_Rectangle, 5) {
    return 1;
}
WEAK_SHIM(gdi32_SelectClipRgn, 2) {
    return 2;   // SIMPLEREGION
}
WEAK_SHIM(gdi32_SetMapMode, 2) {
    return 1;
}
WEAK_SHIM(user32_DrawTextExW, 6) {
    return 0;
}
WEAK_SHIM(user32_FillRect, 3) {
    return 1;
}
WEAK_SHIM(user32_FrameRect, 3) {
    return 1;
}
WEAK_SHIM(user32_InvertRect, 2) {
    return 1;
}
SHIM(msimg32_AlphaBlend, 11) {
    return 1;
}

// ---- the rest ----
SHIM(advapi32_RegCreateKeyExA, 9) {
    return 5;   // ERROR_ACCESS_DENIED: nothing is written to a registry
}
SHIM(advapi32_RegSetValueExA, 6) {
    return 6;   // ERROR_INVALID_HANDLE
}
SHIM(powrprof_CallNtPowerInformation, 5) {
    return 0xC0000001u;
}

// ---- functions with no Mac counterpart: each answers as if the feature is absent, and logs its first call ----
#define ABSENT(sym, n, ret, error)                                                                                     \
    SHIM(sym, n) {                                                                                                     \
        static int once;                                                                                               \
        if (!once++)                                                                                                   \
            rt_log("[absent] %s", #sym);                                                                               \
        if (error)                                                                                                     \
            LAST_ERROR = (error);                                                                                      \
        return (ret);                                                                                                  \
    }
#define INVALID_HANDLE_VALUE 0xFFFFFFFFu
#define ERROR_NOT_SUPPORTED 50u
#define ERROR_FILE_NOT_FOUND 2u
#define ERROR_RESOURCE_TYPE_NOT_FOUND 1813u
// named pipes (a tools/editor link), device control, directory watching, thread contexts (crash dumps)
ABSENT(kernel32_CreateNamedPipeA, 8, INVALID_HANDLE_VALUE, ERROR_NOT_SUPPORTED)
ABSENT(kernel32_ConnectNamedPipe, 2, 0, ERROR_NOT_SUPPORTED)
ABSENT(kernel32_DisconnectNamedPipe, 1, 0, ERROR_NOT_SUPPORTED)
ABSENT(kernel32_GetNamedPipeHandleStateA, 7, 0, ERROR_NOT_SUPPORTED)
ABSENT(kernel32_SetNamedPipeHandleState, 4, 0, ERROR_NOT_SUPPORTED)
ABSENT(kernel32_DeviceIoControl, 8, 0, ERROR_NOT_SUPPORTED)
ABSENT(kernel32_ReadDirectoryChangesW, 8, 0, ERROR_NOT_SUPPORTED)
ABSENT(kernel32_GetThreadContext, 2, 0, ERROR_NOT_SUPPORTED)
ABSENT(kernel32_SetThreadContext, 2, 0, ERROR_NOT_SUPPORTED)
ABSENT(kernel32_OpenThread, 3, 0, ERROR_NOT_SUPPORTED)
ABSENT(kernel32_OpenMutexA, 3, 0, ERROR_FILE_NOT_FOUND)   // no other instance holds it
ABSENT(kernel32_GetThreadPriority, 1, 0, 0)                // THREAD_PRIORITY_NORMAL
ABSENT(kernel32_SetThreadPriorityBoost, 2, 1, 0)
ABSENT(kernel32_IsBadWritePtr, 2, 0, 0)                    // writable
ABSENT(kernel32_SetFileAttributesA, 2, 1, 0)
// DuplicateHandle(source process, source, target process, *target, access, inherit, options): the same handle
SHIM(kernel32_DuplicateHandle, 7) {
    if (ARG(3))
        wr32(ARG(3), ARG(1));
    return 1;
}
// GetLogicalDriveStringsA(length, buffer): one drive, "C:\" (double-terminated)
SHIM(kernel32_GetLogicalDriveStringsA, 2) {
    static const char drives[] = "C:\\\0";
    if (ARG(0) < sizeof drives)
        return sizeof drives;
    memcpy(G2H(ARG(1)), drives, sizeof drives);
    return sizeof drives - 1;
}
// GetSystemPowerStatus(SYSTEM_POWER_STATUS*): on mains power, battery unknown
SHIM(kernel32_GetSystemPowerStatus, 1) {
    uint8_t *status = PTR(0);
    status[0] = 1;      // ACLineStatus: online
    status[1] = 128;    // BatteryFlag: no system battery
    status[2] = 255;    // BatteryLifePercent: unknown
    status[3] = 0;
    wr32(ARG(0) + 4, 0xFFFFFFFFu);   // BatteryLifeTime
    wr32(ARG(0) + 8, 0xFFFFFFFFu);   // BatteryFullLifeTime
    return 1;
}
// version resources: none
ABSENT(version_GetFileVersionInfoSizeA, 2, 0, ERROR_RESOURCE_TYPE_NOT_FOUND)
ABSENT(version_GetFileVersionInfoA, 4, 0, ERROR_RESOURCE_TYPE_NOT_FOUND)
ABSENT(version_VerQueryValueA, 4, 0, 0)
// user32 / gdi32 the splash screen and tools use
ABSENT(user32_UpdateLayeredWindow, 9, 1, 0)
ABSENT(user32_LoadImageA, 6, 0, ERROR_FILE_NOT_FOUND)
ABSENT(user32_LockWorkStation, 0, 0, ERROR_NOT_SUPPORTED)
ABSENT(user32_RegisterDeviceNotificationA, 3, 1, 0)        // a non-null HDEVNOTIFY; no notifications come
ABSENT(user32_UnregisterClassA, 2, 1, 0)
ABSENT(gdi32_ExtEscape, 6, 0, 0)
ABSENT(gdi32_GetPixel, 3, 0xFFFFFFFFu, 0)                  // CLR_INVALID
ABSENT(gdi32_SetPixel, 4, 0xFFFFFFFFu, 0)
ABSENT(gdi32_SetStretchBltMode, 2, 1, 0)
ABSENT(gdi32_StretchBlt, 11, 1, 0)
// routing and cookies (online features)
ABSENT(iphlpapi_GetBestInterface, 2, ERROR_NOT_SUPPORTED, 0)
ABSENT(iphlpapi_GetBestInterfaceEx, 2, ERROR_NOT_SUPPORTED, 0)
ABSENT(iphlpapi_GetBestRoute, 3, ERROR_NOT_SUPPORTED, 0)
ABSENT(iphlpapi_GetIpAddrTable, 3, ERROR_NOT_SUPPORTED, 0)
ABSENT(wininet_InternetGetCookieExA, 6, 0, ERROR_NOT_SUPPORTED)
ABSENT(wininet_InternetSetCookieExA, 5, 0, ERROR_NOT_SUPPORTED)
// Winsock 2 overlapped/event I/O (multiplayer): sockets of this kind don't open
#define WSA_INVALID_EVENT 0u
#define WSAEOPNOTSUPP 10045u
#define SOCKET_ERROR 0xFFFFFFFFu
ABSENT(ws2_32_WSASocketA, 6, INVALID_HANDLE_VALUE, WSAEOPNOTSUPP)   // INVALID_SOCKET
ABSENT(ws2_32_WSACreateEvent, 0, WSA_INVALID_EVENT, WSAEOPNOTSUPP)
ABSENT(ws2_32_WSACloseEvent, 1, 1, 0)
ABSENT(ws2_32_WSAResetEvent, 1, 1, 0)
ABSENT(ws2_32_WSAWaitForMultipleEvents, 5, 0x102u, 0)             // WSA_WAIT_TIMEOUT
ABSENT(ws2_32_WSAGetOverlappedResult, 5, 0, WSAEOPNOTSUPP)
ABSENT(ws2_32_WSARecvFrom, 9, SOCKET_ERROR, WSAEOPNOTSUPP)
ABSENT(ws2_32_WSASendTo, 9, SOCKET_ERROR, WSAEOPNOTSUPP)
// waveOut (Bink's fallback sound output): no wave device, so Bink plays through what else it has
#define MMSYSERR_NODRIVER 6u
#define MMSYSERR_INVALHANDLE 5u
ABSENT(winmm_waveOutOpen, 6, MMSYSERR_NODRIVER, 0)
ABSENT(winmm_waveOutClose, 1, MMSYSERR_INVALHANDLE, 0)
ABSENT(winmm_waveOutPause, 1, MMSYSERR_INVALHANDLE, 0)
ABSENT(winmm_waveOutRestart, 1, MMSYSERR_INVALHANDLE, 0)
ABSENT(winmm_waveOutReset, 1, MMSYSERR_INVALHANDLE, 0)
ABSENT(winmm_waveOutSetVolume, 2, MMSYSERR_INVALHANDLE, 0)
ABSENT(winmm_waveOutPrepareHeader, 3, MMSYSERR_INVALHANDLE, 0)
ABSENT(winmm_waveOutUnprepareHeader, 3, MMSYSERR_INVALHANDLE, 0)
ABSENT(winmm_waveOutWrite, 3, MMSYSERR_INVALHANDLE, 0)
// VariantInit(VARIANT*): VT_EMPTY
SHIM(oleaut32_ord8, 1) {
    if (ARG(0))
        memset(G2H(ARG(0)), 0, 16);
    return 0;
}
// CryptoAPI: no provider opens (systemdetection.dll checks for one)
#define NTE_BAD_KEYSET 0x80090016u
ABSENT(advapi32_CryptAcquireContextW, 5, 0, NTE_BAD_KEYSET)
ABSENT(advapi32_CryptReleaseContext, 2, 1, 0)
ABSENT(advapi32_CryptGenKey, 4, 0, NTE_BAD_KEYSET)
ABSENT(advapi32_CryptDestroyKey, 1, 1, 0)
ABSENT(advapi32_CryptEncrypt, 7, 0, NTE_BAD_KEYSET)
ABSENT(advapi32_CryptDecrypt, 6, 0, NTE_BAD_KEYSET)
ABSENT(kernel32_HeapQueryInformation, 5, 0, ERROR_NOT_SUPPORTED)
ABSENT(kernel32_IsBadReadPtr, 2, 0, 0)   // readable
// glGetString: NULL (no context), or with RT_F2_GL_STRINGS a GL 2.1 driver's strings for hardware probes
SHIM(opengl32_glGetString, 1) {
    static uint32_t vendor, renderer, version, extensions, shading_language;
    if (!(rt_game.features2 & RT_F2_GL_STRINGS))
        return 0;
    if (!vendor) {
        vendor = gstrdup("Apple");
        renderer = gstrdup("Apple GPU");
        version = gstrdup("2.1");
        extensions = gstrdup("GL_ARB_fragment_program GL_ARB_fragment_shader GL_ARB_vertex_program "
                             "GL_ARB_vertex_shader GL_ARB_shading_language_100 GL_EXT_gpu_shader4");
        shading_language = gstrdup("1.20");
    }
    switch (ARG(0)) {
    case 0x1F00:   // GL_VENDOR
        return vendor;
    case 0x1F01:   // GL_RENDERER
        return renderer;
    case 0x1F02:   // GL_VERSION
        return version;
    case 0x1F03:   // GL_EXTENSIONS
        return extensions;
    case 0x8B8C:   // GL_SHADING_LANGUAGE_VERSION
        return shading_language;
    }
    return 0;
}
// VariantChangeType (12): can't convert. Get/Set/CreateErrorInfo (200-202): no error objects
ABSENT(oleaut32_ord12, 4, 0x80020005u, 0)   // DISP_E_TYPEMISMATCH
SHIM(oleaut32_ord200, 2) {
    if (ARG(1))
        wr32(ARG(1), 0);
    return 1;   // S_FALSE: no error object
}
ABSENT(oleaut32_ord201, 2, 0, 0)
SHIM(oleaut32_ord202, 1) {
    if (ARG(0))
        wr32(ARG(0), 0);
    return 0x80004001u;   // E_NOTIMPL
}
