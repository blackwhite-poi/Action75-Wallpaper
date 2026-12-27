#include <d3d12.h>
#include <dxgi.h>

// Built only into the test worker. The tested process still starts with the
// production AppContainer, job, private desktop, mailbox and real pack loader.
// Faults replace D3D12CreateDevice at the Windows API boundary, not the policy.
HRESULT WINAPI TestD3D12CreateDevice(IUnknown *adapter, D3D_FEATURE_LEVEL level,
                                    REFIID iid, void **device) {
  if (GetFileAttributesW(L"pack/device-unsupported") != INVALID_FILE_ATTRIBUTES)
    return DXGI_ERROR_UNSUPPORTED;
  if (GetFileAttributesW(L"pack/device-denied") != INVALID_FILE_ATTRIBUTES)
    return E_ACCESSDENIED;
  if (GetFileAttributesW(L"pack/device-hang") != INVALID_FILE_ATTRIBUTES) {
    Sleep(30000);
    return E_FAIL;
  }
  // A separate link-time test image contains this function. The default
  // branch calls the normal system implementation with unchanged arguments.
  const HMODULE module = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!module)
    return HRESULT_FROM_WIN32(GetLastError());
  const auto create = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(
      GetProcAddress(module, "D3D12CreateDevice"));
  const HRESULT result = create ? create(adapter, level, iid, device) : E_NOINTERFACE;
  // Keep the runtime resident for the lifetime of the test device.
  return result;
}