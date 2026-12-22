/* <dwmapi.h> for the wasm32 build. No compositor: DwmGetCompositionTimingInfo is not
 * answered unless the host says when its display refreshes (port_host.h, refresh: the PS3);
 * otherwise the frame pacer takes the display mode's refresh rate instead, as it does on a
 * machine without DWM. */
#ifndef PORT_WASM_DWMAPI_H
#define PORT_WASM_DWMAPI_H
#include <windows.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef ULONGLONG DWM_FRAME_COUNT;
typedef ULONGLONG QPC_TIME;
typedef struct _UNSIGNED_RATIO { UINT32 uiNumerator, uiDenominator; } UNSIGNED_RATIO;
#pragma pack(push, 1)
typedef struct _DWM_TIMING_INFO {
    UINT32 cbSize;
    UNSIGNED_RATIO rateRefresh;
    QPC_TIME qpcRefreshPeriod;
    UNSIGNED_RATIO rateCompose;
    QPC_TIME qpcVBlank;
    DWM_FRAME_COUNT cRefresh;
    UINT cDXRefresh;
    QPC_TIME qpcCompose;
    DWM_FRAME_COUNT cFrame;
    UINT cDXPresent;
    DWM_FRAME_COUNT cRefreshFrame, cFrameSubmitted;
    UINT cDXPresentSubmitted;
    DWM_FRAME_COUNT cFrameConfirmed;
    UINT cDXPresentConfirmed;
    DWM_FRAME_COUNT cRefreshConfirmed;
    UINT cDXRefreshConfirmed;
    DWM_FRAME_COUNT cFramesLate;
    UINT cFramesOutstanding;
    DWM_FRAME_COUNT cFrameDisplayed;
    QPC_TIME qpcFrameDisplayed;
    DWM_FRAME_COUNT cRefreshFrameDisplayed, cFrameComplete;
    QPC_TIME qpcFrameComplete;
    DWM_FRAME_COUNT cFramePending;
    QPC_TIME qpcFramePending;
    DWM_FRAME_COUNT cFramesDisplayed, cFramesComplete, cFramesPending, cFramesAvailable, cFramesDropped,
        cFramesMissed, cRefreshNextDisplayed, cRefreshNextPresented, cRefreshesDisplayed, cRefreshesPresented,
        cRefreshStarted;
    ULONGLONG cPixelsReceived, cPixelsDrawn;
    DWM_FRAME_COUNT cBuffersEmpty;
} DWM_TIMING_INFO;
#pragma pack(pop)
HRESULT WINAPI DwmFlush(void);
HRESULT WINAPI DwmIsCompositionEnabled(BOOL *);
HRESULT WINAPI DwmSetWindowAttribute(HWND, DWORD, LPCVOID, DWORD);
HRESULT WINAPI DwmGetCompositionTimingInfo(HWND, DWM_TIMING_INFO *);
#ifdef __cplusplus
}
#endif
#endif
