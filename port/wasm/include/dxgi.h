/* <dxgi.h> for the wasm32 build: the interface shapes the port's diagnostics name.
 * There is no DXGI here: LoadLibraryA("dxgi.dll") fails (win32_shim.cpp), which every
 * caller already treats as "a machine with no DXGI", so these are never called.
 * Method order follows the real headers so a stray call lands where it would. */
#ifndef PORT_WASM_DXGI_H
#define PORT_WASM_DXGI_H
#include <windows.h>
typedef struct DXGI_ADAPTER_DESC1 {
    WCHAR Description[128];
    UINT VendorId, DeviceId, SubSysId, Revision;
    SIZE_T DedicatedVideoMemory, DedicatedSystemMemory, SharedSystemMemory;
    LUID AdapterLuid;
    UINT Flags;
} DXGI_ADAPTER_DESC1;
#ifdef __cplusplus
struct __declspec(uuid("00000000-0000-0000-c000-000000000046")) IUnknown {
    virtual HRESULT WINAPI QueryInterface(REFIID, void **) = 0;
    virtual ULONG WINAPI AddRef(void) = 0;
    virtual ULONG WINAPI Release(void) = 0;
};
struct __declspec(uuid("aec22fb8-76f3-4639-9be0-28eb43a67a2e")) IDXGIObject : IUnknown {
    virtual HRESULT WINAPI SetPrivateData(REFGUID, UINT, const void *) = 0;
    virtual HRESULT WINAPI SetPrivateDataInterface(REFGUID, const IUnknown *) = 0;
    virtual HRESULT WINAPI GetPrivateData(REFGUID, UINT *, void *) = 0;
    virtual HRESULT WINAPI GetParent(REFIID, void **) = 0;
};
struct __declspec(uuid("54ec77fa-1377-44e6-8c32-88fd5f44c84c")) IDXGIDevice : IDXGIObject {
};
struct IDXGIOutput;
struct __declspec(uuid("2411e7e1-12ac-4ccf-bd14-9798e8534dc0")) IDXGIAdapter : IDXGIObject {
    virtual HRESULT WINAPI EnumOutputs(UINT, IDXGIOutput **) = 0;
    virtual HRESULT WINAPI GetDesc(void *) = 0;
    virtual HRESULT WINAPI CheckInterfaceSupport(REFGUID, LARGE_INTEGER *) = 0;
};
struct __declspec(uuid("29038f61-3839-4626-91fd-086879011a05")) IDXGIAdapter1 : IDXGIAdapter {
    virtual HRESULT WINAPI GetDesc1(DXGI_ADAPTER_DESC1 *) = 0;
};
struct __declspec(uuid("7b7166ec-21c7-44ae-b21a-c9ae321ae369")) IDXGIFactory : IDXGIObject {
    virtual HRESULT WINAPI EnumAdapters(UINT, IDXGIAdapter **) = 0;
    virtual HRESULT WINAPI MakeWindowAssociation(HWND, UINT) = 0;
    virtual HRESULT WINAPI GetWindowAssociation(HWND *) = 0;
    virtual HRESULT WINAPI CreateSwapChain(IUnknown *, void *, void **) = 0;
    virtual HRESULT WINAPI CreateSoftwareAdapter(HMODULE, IDXGIAdapter **) = 0;
};
struct __declspec(uuid("770aae78-f26f-4dba-a829-253c83d1b387")) IDXGIFactory1 : IDXGIFactory {
    virtual HRESULT WINAPI EnumAdapters1(UINT, IDXGIAdapter1 **) = 0;
    virtual BOOL WINAPI IsCurrent(void) = 0;
};
#endif
#endif
