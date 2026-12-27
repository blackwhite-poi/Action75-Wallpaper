#pragma once

#include <d3d11.h>
#include <initializer_list>

namespace action75::detail {
// Delay imports raise a loader exception for a missing DLL or entry point.
// Check the exact exports before the first call and retain the system module
// for the process lifetime, including through media shutdown callbacks.
inline bool systemExports(const wchar_t *dll, std::initializer_list<const char *> names) {
  const auto module = LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!module)
    return false;
  for (const auto *name : names) {
    if (!GetProcAddress(module, name)) {
      FreeLibrary(module);
      return false;
    }
  }
  return true;
}

inline bool mediaPlatformAvailable() {
  static const bool available = systemExports(L"mfplat.dll",
      {"MFStartup", "MFShutdown", "MFCreateDXGIDeviceManager", "MFCreateAttributes"});
  return available;
}

inline bool shaderCompilerAvailable() {
  static const bool available = systemExports(L"d3dcompiler_47.dll", {"D3DCompile"});
  return available;
}

template<class Create>
HRESULT createGraphicsDevice(bool software, Create create) {
  constexpr UINT graphics = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
  if (software)
    return create(graphics);
  const auto hr = create(graphics | D3D11_CREATE_DEVICE_VIDEO_SUPPORT);
  return FAILED(hr) ? create(graphics) : hr;
}
} // namespace action75::detail
