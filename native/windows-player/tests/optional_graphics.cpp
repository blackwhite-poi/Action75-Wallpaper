#include "OptionalGraphics.h"
#include <vector>

int main() {
  using namespace action75::detail;
  constexpr UINT graphics = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
  constexpr UINT video = graphics | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
  std::vector<UINT> flags;
  const auto trial = [&](bool software, HRESULT first, HRESULT retry) {
    flags.clear();
    return createGraphicsDevice(software, [&](UINT requested) {
      flags.push_back(requested);
      return flags.size() == 1 ? first : retry;
    });
  };
  if (trial(false, E_INVALIDARG, S_OK) != S_OK || flags != std::vector<UINT>{video, graphics}) return 1;
  if (trial(false, S_OK, E_FAIL) != S_OK || flags != std::vector<UINT>{video}) return 2;
  if (trial(false, E_INVALIDARG, E_FAIL) != E_FAIL || flags != std::vector<UINT>{video, graphics}) return 3;
  if (trial(true, E_FAIL, S_OK) != E_FAIL || flags != std::vector<UINT>{graphics}) return 4;

  if (!systemExports(L"kernel32.dll", {"GetCurrentProcessId"})) return 5;
  if (systemExports(L"kernel32.dll", {"GetCurrentProcessId", "Action75MissingExport"})) return 6;
  if (systemExports(L"Action75MissingRuntime.dll", {"D3DCompile"})) return 7;
}
