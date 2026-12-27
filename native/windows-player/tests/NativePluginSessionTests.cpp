#include "NativePluginSession.h"
#include "Dx12Output.h"
#include <dcomp.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <optional>
#include <wrl/client.h>
#include <iostream>
#include <algorithm>
#include <fstream>
#include <thread>
#include <string_view>
#include <sddl.h>
#include <userenv.h>
#include <objbase.h>
#include <winioctl.h>
#include <stdexcept>
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "d3d12.lib")
using action75::NativePluginSession;
using action75::FrameHandoff;
using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;
namespace action75::detail {
FrameHandoff completeShared11Handoff(IDXGIKeyedMutex *, ID3D11DeviceContext *, ID3D11Texture2D *,
                                     ID3D11Texture2D *, const std::optional<ULONGLONG> &, bool discard);
std::wstring workerStageSddl(PCWSTR appContainerSid);
void retryWorkerCleanup(const fs::path &, decltype(&DeleteAppContainerProfile));
}
namespace {
void require(bool condition, const char *what) {
  if (!condition)
    throw std::runtime_error(what);
}
// Exercise the production post-reply handoff on two actual WARP devices.
// No worker protocol or GPU stall injection: the peer owns key 0 until
// deliberately returning key 1. The host must not touch the texture early.
void testShared11Handoff(ID3D11Device *device, ID3D11DeviceContext *context) {
  using action75::detail::completeShared11Handoff;
  ComPtr<ID3D11Device> peer;
  ComPtr<ID3D11DeviceContext> peerContext;
  ComPtr<ID3D11Device1> peer1;
  require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                     D3D11_SDK_VERSION, &peer, nullptr, &peerContext)) &&
          SUCCEEDED(peer.As(&peer1)), "DX11 WARP peer device");
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = 8;
  desc.Height = 4;
  desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
  desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET;
  desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
  ComPtr<ID3D11Texture2D> shared, remote, target, readback;
  ComPtr<IDXGIKeyedMutex> hostMutex, peerMutex;
  ComPtr<IDXGIResource1> resource;
  require(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &shared)) &&
          SUCCEEDED(shared.As(&hostMutex)) && SUCCEEDED(shared.As(&resource)), "DX11 shared texture");
  HANDLE handle = nullptr;
  require(SUCCEEDED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                nullptr, &handle)), "DX11 shared handle");
  const HRESULT opened = peer1->OpenSharedResource1(handle, IID_PPV_ARGS(&remote));
  CloseHandle(handle);
  require(SUCCEEDED(opened) && SUCCEEDED(remote.As(&peerMutex)), "DX11 peer opened shared texture");
  desc.MiscFlags = 0;
  ComPtr<ID3D11RenderTargetView> peerView, hostView;
  require(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &target)) &&
          SUCCEEDED(device->CreateRenderTargetView(target.Get(), nullptr, &hostView)) &&
          SUCCEEDED(peer->CreateRenderTargetView(remote.Get(), nullptr, &peerView)), "DX11 output views");
  desc.BindFlags = 0;
  desc.Usage = D3D11_USAGE_STAGING;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  require(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &readback)), "DX11 readback");
  auto color = [&](BYTE red, BYTE blue) {
    context->CopyResource(readback.Get(), target.Get());
    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &map))) return false;
    bool ok = true;
    for (UINT y = 0; y < desc.Height; ++y) {
      for (UINT x = 0; x < desc.Width; ++x) {
        const auto *p = static_cast<const BYTE *>(map.pData) + y * map.RowPitch + x * 4;
        ok = ok && p[0] == red && p[1] == 0 && p[2] == blue && p[3] == 255;
      }
    }
    context->Unmap(readback.Get(), 0);
    return ok;
  };
  constexpr float red[]{1, 0, 0, 1}, blue[]{0, 0, 1, 1};
  context->ClearRenderTargetView(hostView.Get(), blue);
  require(color(0, 255), "DX11 known idle pixel");
  require(peerMutex->AcquireSync(0, 1000) == S_OK, "DX11 peer owns initial key");
  peerContext->ClearRenderTargetView(peerView.Get(), red);
  peerContext->Flush();
  auto poll = [&](std::optional<ULONGLONG> deadline, bool discard = false) {
    return completeShared11Handoff(hostMutex.Get(), context, shared.Get(),
                                   discard ? nullptr : target.Get(), deadline, discard);
  };
  auto began = GetTickCount64();
  for (int attempt = 0; attempt < 3; ++attempt) {
    const auto sample = GetTickCount64();
    require(poll(began) == FrameHandoff::Pending && GetTickCount64() - sample < 120,
            "DX11 key was not yet returned; poll must be pending and prompt");
    Sleep(5);
  }
  require(color(0, 255), "DX11 pending handoff changed displayed pixels");
  require(peerMutex->ReleaseSync(1) == S_OK, "DX11 peer returns key 1");
  while (poll(began) == FrameHandoff::Pending) {
    require(GetTickCount64() - began < 150, "DX11 shared copy completion");
    Sleep(5);
  }
  require(color(255, 0) && peerMutex->AcquireSync(0, 1000) == S_OK,
          "DX11 copy returned key 0 and red output");

  // A fresh frame has not returned key 1 at all. The same deadline must
  // expire without acquiring or copying the pending texture.
  peerContext->ClearRenderTargetView(peerView.Get(), blue);
  peerContext->Flush();
  began = GetTickCount64();
  bool timedOut = false;
  while (GetTickCount64() - began < 500) {
    try {
      require(poll(began, true) == FrameHandoff::Pending, "DX11 late discard acquired an unreturned key");
    } catch (const std::runtime_error &failure) {
      if (std::string_view(failure.what()) != "Wallpaper shared texture timed out") throw;
      timedOut = true;
      break;
    }
    Sleep(5);
  }
  const auto elapsed = GetTickCount64() - began;
  require(timedOut && elapsed >= 140 && elapsed < 500 && color(255, 0), "DX11 bounded post-reply timeout");
  require(peerMutex->ReleaseSync(1) == S_OK, "DX11 return discarded key");
  began = GetTickCount64();
  while (poll(began, true) == FrameHandoff::Pending) {
    require(GetTickCount64() - began < 150, "DX11 discard completion");
    Sleep(5);
  }
  require(color(255, 0) && peerMutex->AcquireSync(0, 1000) == S_OK &&
          peerMutex->ReleaseSync(0) == S_OK, "DX11 discard returns key without replacing output");
  std::cout << "DX11 real keyed mutex pending/copy/discard returned ownership; timeout " << elapsed << " ms passed\n";
}
std::wstring uniqueId() {
  GUID id{};
  wchar_t text[40]{};
  require(SUCCEEDED(CoCreateGuid(&id)) && StringFromGUID2(id, text, 40), "test GUID");
  return std::wstring(text + 1, 36);
}
struct TestDirectory {
  fs::path path;
  ~TestDirectory() {
    std::error_code ignored;
    fs::remove_all(path, ignored);
  }
};
void makeOld(const fs::path &stage) {
  FILETIME time{};
  GetSystemTimeAsFileTime(&time);
  ULARGE_INTEGER ticks{};
  ticks.LowPart = time.dwLowDateTime;
  ticks.HighPart = time.dwHighDateTime;
  ticks.QuadPart -= 48ull * 3600 * 10000000;
  time = {ticks.LowPart, ticks.HighPart};
  HANDLE h = CreateFileW(stage.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                         nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  require(h != INVALID_HANDLE_VALUE, "open test stage");
  const BOOL ok = SetFileTime(h, &time, nullptr, &time);
  CloseHandle(h);
  require(ok, "age test stage");
}
// Junctions work on NTFS without the symlink privilege or Developer Mode.
void createTestJunction(const fs::path &link, const fs::path &target) {
  const auto substitute = L"\\??\\" + target.native();
  struct Junction {
    DWORD tag = IO_REPARSE_TAG_MOUNT_POINT;
    WORD length{}, reserved{}, substituteOffset{}, substituteLength{}, printOffset{}, printLength{};
    wchar_t paths[2 * MAX_PATH + 8]{};
  } data;
  require(substitute.size() + target.native().size() + 2 <= std::size(data.paths), "junction length");
  data.substituteLength = static_cast<WORD>(substitute.size() * sizeof(wchar_t));
  data.printOffset = data.substituteLength + sizeof(wchar_t);
  data.printLength = static_cast<WORD>(target.native().size() * sizeof(wchar_t));
  data.length = static_cast<WORD>(8 + data.printOffset + data.printLength + sizeof(wchar_t));
  std::copy(substitute.begin(), substitute.end(), data.paths);
  std::copy(target.native().begin(), target.native().end(), data.paths + substitute.size() + 1);
  require(fs::create_directory(link), "junction directory");
  HANDLE h = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                         FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  require(h != INVALID_HANDLE_VALUE, "open junction");
  DWORD bytes = 0;
  const BOOL ok = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, &data, data.length + 8,
                                  nullptr, 0, &bytes, nullptr);
  CloseHandle(h);
  require(ok, "set junction");
}
void testCleanup(const fs::path &root) {
  constexpr auto image = L"Action75WallpaperWorker.exe";
  constexpr auto asset = L"pack/nested/wallpaper.dll";
  auto fixture = [&](bool matching = true, bool old = true, std::wstring id = uniqueId()) {
    auto dir = root / (L"Action75-worker-" + id);
    const auto profile = L"Action75.Wallpaper." + (matching ? id : uniqueId());
    PSID sid = nullptr;
    LPWSTR text = nullptr;
    require(SUCCEEDED(DeriveAppContainerSidFromAppContainerName(profile.c_str(), &sid)) &&
            ConvertSidToStringSidW(sid, &text), "derive test SID");
    const auto acl = action75::detail::workerStageSddl(text);
    FreeSid(sid);
    LocalFree(text);
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    require(ConvertStringSecurityDescriptorToSecurityDescriptorW(
                acl.c_str(), SDDL_REVISION_1, &descriptor, nullptr), "test ACL");
    PSID owner = nullptr;
    BOOL defaulted = TRUE;
    alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
    DWORD required = 0;
    require(GetTokenInformation(GetCurrentProcessToken(), TokenUser, user, sizeof(user), &required) &&
            GetSecurityDescriptorOwner(descriptor, &owner, &defaulted) && owner && !defaulted &&
            EqualSid(owner, reinterpret_cast<TOKEN_USER *>(user)->User.Sid),
            "worker stage must explicitly belong to the account that reclaims it");
    SECURITY_ATTRIBUTES access{sizeof(access), descriptor, FALSE};
    const BOOL created = CreateDirectoryW(dir.c_str(), &access);
    LocalFree(descriptor);
    require(created && fs::create_directories((dir / asset).parent_path()), "test stage");
    require((std::ofstream(dir / asset) << "data") && (std::ofstream(dir / image) << "copy"),
            "write test files");
    if (old)
      makeOld(dir);
    return dir;
  };
  auto marker = [](fs::path dir) { return dir += L".cleanup"; };
  auto scan = [&] {
    action75::detail::retryWorkerCleanup(root, [](PCWSTR) -> HRESULT { return S_OK; });
  };
  // Sort incomplete legacy copies before all other entries on NTFS. They must
  // remain untouched without exhausting the 16-entry reclaim quota.
  fs::path incomplete[17];
  for (unsigned i = 0; i < std::size(incomplete); ++i) {
    auto &dir = incomplete[i];
    dir = fixture(true, true, L"00000000-0000-0000-0000-0000000000" + std::to_wstring(10 + i));
    require(fs::remove(dir / image), "make partial stage");
    makeOld(dir);
  }
  const auto orphan = fixture(), recent = fixture(true, false), mismatch = fixture(false);
  const auto partial = fixture(), extra = fixture(), locked = fixture(), linked = fixture();
  const auto malformed = fixture(), live = fixture(), pending = fixture(true, false);
  const auto foreign = root / (L"Action75-worker-" + uniqueId());
  fs::create_directories((foreign / asset).parent_path());
  std::ofstream(foreign / asset) << "keep";
  std::ofstream(foreign / image) << "keep";
  makeOld(foreign);
  fs::remove(partial / image);
  makeOld(partial);
  std::ofstream(extra / L"extra") << "keep";
  makeOld(extra);
  std::ofstream(marker(malformed)) << "invalid";
  std::ofstream(marker(pending)) << "Action75WorkerCleanupV1";
  std::ofstream(marker(mismatch)) << "Action75WorkerCleanupV1";
  struct {
    char tag[sizeof("Action75WorkerCleanupV2")] = "Action75WorkerCleanupV2";
    DWORD pid = GetCurrentProcessId();
    FILETIME created{};
  } record;
  FILETIME exit{}, kernel{}, user{};
  require(GetProcessTimes(GetCurrentProcess(), &record.created, &exit, &kernel, &user), "test PID");
  std::ofstream(marker(live), std::ios::binary).write(reinterpret_cast<char *>(&record), sizeof(record));
  const auto recycled = fixture(true, false);
  record.created.dwLowDateTime ^= 1;
  std::ofstream(marker(recycled), std::ios::binary).write(reinterpret_cast<char *>(&record), sizeof(record));
  // A forced host exit before the executable was copied leaves a recorded
  // partial stage. Only this copy may be recovered.
  const auto interrupted = fixture(true, false);
  require(fs::remove(interrupted / image), "make interrupted stage");
  std::ofstream(marker(interrupted), std::ios::binary).write(reinterpret_cast<char *>(&record), sizeof(record));
  const auto sentinel = root / L"outside";
  fs::create_directory(sentinel);
  std::ofstream(sentinel / L"keep") << "protected";
  fs::create_hard_link(sentinel / L"keep", linked / L"pack/link");
  const auto reparse = fixture();
  const auto link = reparse / L"pack/nested/reparse";
  createTestJunction(link, sentinel);
  const auto alias = root.parent_path() / L"alias";
  createTestJunction(alias, root);
  action75::detail::retryWorkerCleanup(alias, [](PCWSTR) -> HRESULT { return S_OK; });
  require(fs::exists(orphan / image) && fs::exists(marker(pending)), "scanned a redirected temp root");
  require(RemoveDirectoryW(alias.c_str()), "remove test alias");
  const auto mapped = fixture();
  wchar_t self[32768]{};
  require(GetModuleFileNameW(nullptr, self, 32768) &&
          fs::copy_file(self, mapped / image, fs::copy_options::overwrite_existing), "copy test image");
  makeOld(mapped);
  HANDLE exe = CreateFileW((mapped / image).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
  require(exe != INVALID_HANDLE_VALUE, "open image");
  HANDLE section = CreateFileMappingW(exe, nullptr, PAGE_READONLY | SEC_IMAGE, 0, 0, nullptr);
  CloseHandle(exe);
  require(section != nullptr, "map image section");
  auto view = MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0);
  CloseHandle(section);
  require(view != nullptr, "image view");
  HANDLE held = CreateFileW((locked / asset).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                            OPEN_EXISTING, 0, nullptr);
  require(held != INVALID_HANDLE_VALUE, "lock nested asset");
  scan();
  CloseHandle(held);
  UnmapViewOfFile(view);
  require(!fs::exists(orphan), "old unrecorded stage survived");
  require(!fs::exists(pending), "recorded V1 stage survived");
  require(!fs::exists(marker(pending)), "recorded V1 cleanup marker survived");
  require(!fs::exists(recycled) && !fs::exists(marker(recycled)), "recycled PID blocked cleanup");
  require(!fs::exists(interrupted) && !fs::exists(marker(interrupted)), "interrupted copy survived");
  for (const auto &dir : incomplete)
    require(fs::exists(dir / asset), "unrecorded partial stage deleted");
  for (const auto &dir : {recent, mismatch, extra, locked, linked, malformed, live, foreign, mapped})
    require(fs::exists(dir / image) && fs::exists(dir / asset), "unsafe partial deletion");
  require(fs::exists(partial / asset) && fs::exists(marker(malformed)) && fs::exists(marker(live)) &&
          fs::exists(marker(mismatch)) && fs::exists(sentinel / L"keep"), "lost protected data");
  require(fs::exists(reparse / image) && fs::exists(reparse / asset) && fs::exists(link / L"keep"),
          "walked a reparse point");
  require(RemoveDirectoryW(link.c_str()), "remove test junction");
  scan();
  require(!fs::exists(locked) && !fs::exists(mapped), "released stage not retried");
  std::cout << "isolated worker stage cleanup passed\n";
}
} // namespace

int wmain(int argc, wchar_t **argv) {
  if (argc < 2)
    return 1;
  // Keep the entire session suite, including its startup scan, off the real temp tree.
  const auto isolated = fs::temp_directory_path() / (L"a75-" + uniqueId());
  if (!fs::create_directory(isolated))
    return 30;
  TestDirectory privateTemp{isolated};
  if (!SetEnvironmentVariableW(L"TMP", isolated.c_str()) ||
      !SetEnvironmentVariableW(L"TEMP", isolated.c_str()) || !fs::equivalent(fs::temp_directory_path(), isolated))
    return 31;
  try {
    const auto cleanupRoot = isolated / L"cleanup";
    require(fs::create_directory(cleanupRoot), "cleanup fixture");
    testCleanup(cleanupRoot);
  } catch (const std::exception &error) {
    std::cerr << "cleanup: " << error.what() << '\n';
    return 32;
  }
  if (std::wstring_view(argv[1]) == L"--cleanup-only")
    return 0;
  // The manager's import trial already puts the host in a two-process job.
  HANDLE trialJob = CreateJobObjectW(nullptr, nullptr);
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION trial{};
  trial.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
  trial.BasicLimitInformation.ActiveProcessLimit = 2;
  if (!trialJob ||
      !SetInformationJobObject(trialJob, JobObjectExtendedLimitInformation, &trial,
                               sizeof(trial)) ||
      !AssignProcessToJobObject(trialJob, GetCurrentProcess()))
    return 15;
  auto driver = (argc == 3) ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_WARP;
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> ctx;
  if (FAILED(D3D11CreateDevice(nullptr, driver, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                               nullptr, &ctx)))
    return 2;
  if (driver == D3D_DRIVER_TYPE_WARP) {
    try {
      testShared11Handoff(device.Get(), ctx.Get());
    } catch (const std::exception &failure) {
      std::cerr << "DX11 keyed mutex handoff: " << failure.what() << '\n';
      return 75;
    }
  }
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = 32;
  desc.Height = 16;
  desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
  desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET;
  ComPtr<ID3D11Texture2D> out, read;
  ComPtr<ID3D11RenderTargetView> rtv;
  if (FAILED(device->CreateTexture2D(&desc, nullptr, &out)) ||
      FAILED(device->CreateRenderTargetView(out.Get(), nullptr, &rtv)))
    return 3;
  ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
  desc.BindFlags = 0;
  desc.Usage = D3D11_USAGE_STAGING;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  if (FAILED(device->CreateTexture2D(&desc, nullptr, &read)))
    return 4;
  std::filesystem::path dll = std::filesystem::absolute(argv[1]);
  NativePluginSession session;
  require(!session.dataMetrics(), "inactive session cannot report data-worker metrics");
  std::string error;
  auto fail = [&](int n) {
    std::cerr << n << " " << error << std::endl;
    return n;
  };
  // A superseded launch must stop before inspecting the target or staging a pack.
  HANDLE cancelled = CreateEventW(nullptr, TRUE, TRUE, nullptr);
  if (!cancelled)
    return 19;
  const bool launched = session.start12(nullptr, dll.parent_path(), dll.filename(), 32, 16,
                                        "{}", error, 15000, cancelled);
  CloseHandle(cancelled);
  if (launched || session.active() || error != "Wallpaper selection cancelled")
    return fail(20);
  error.clear();
  if (!session.start(device.Get(), dll.parent_path(), dll.filename(), 32, 16, "{}", error))
    return fail(5);
  require(!session.dataMetrics(), "native executable cannot report compiled-data metrics");
  // All four public launch entry points must keep this initialized scene
  // alive until a candidate commits. Pre-cancel avoids starting another
  // process inside the two-process trial Job used by this suite.
  const auto oldPid = session.workerPid();
  const auto preserved = [&] {
    return session.active() && session.workerPid() == oldPid &&
           session.renderAbi() == 1 && !session.renderTimedOut() &&
           !session.initializationTimedOutInPlugin() && !session.stagingBusy();
  };
  cancelled = CreateEventW(nullptr, TRUE, TRUE, nullptr);
  if (!cancelled)
    return fail(101);
  const auto cancelledCandidate = [&](bool started) {
    return !started && error == "Wallpaper selection cancelled" &&
           !session.canRetryWithOtherOutput() && preserved();
  };
  const bool allCancelled =
      cancelledCandidate(session.start(nullptr, dll.parent_path(), dll.filename(), 32, 16, "{}", error, cancelled)) &&
      cancelledCandidate(session.start12(nullptr, dll.parent_path(), dll.filename(), 32, 16, "{}", error, 5000, cancelled)) &&
      cancelledCandidate(session.startData(nullptr, dll.parent_path(), 32, 16, "{}", error, cancelled)) &&
      cancelledCandidate(session.startComposition({}, nullptr, dll.parent_path(), dll.filename(), 32, 16,
                                                   "{}", error, false, 5000, cancelled));
  CloseHandle(cancelled);
  if (!allCancelled)
    return fail(102);
  // No composition target gives a route-specific Shared retry even though
  // no worker launched. The same error on a shared route must reset it.
  if (session.startComposition({}, nullptr, dll.parent_path(), dll.filename(), 32, 16, "{}", error) ||
      error != "Invalid wallpaper render target" || !session.canRetryWithSharedOutput() || !preserved())
    return fail(103);
  if (session.start12(nullptr, dll.parent_path(), dll.filename(), 32, 16, "{}", error) ||
      error != "Invalid wallpaper render target" || session.canRetryWithOtherOutput() || !preserved())
    return fail(104);
  if (session.startData(nullptr, dll.parent_path(), 32, 16, "{}", error) ||
      error != "Invalid compiled data render target" || session.canRetryWithOtherOutput() || !preserved())
    return fail(105);
  action75::ExecutableLaunchPolicy needsDecision{};
  needsDecision.route = action75::ExecutableRoute::NeedsDecision;
  if (session.start(device.Get(), dll.parent_path(), dll.filename(), 32, 16, "{}", error, nullptr, needsDecision) ||
      error != "Wallpaper execution decision required" || session.canRetryWithOtherOutput() || !preserved())
    return fail(106);
  std::cout << "Candidate transaction: four cancellation routes, retry reset and authority rejection preserve active worker\n";
  bool hit = false;
  if (!session.hitTest(0.2f, 0, hit, error) || !hit)
    return fail(6);
  A75Event key{};
  key.type = A75_KEY_DOWN;
  key.size = sizeof(key);
  key.code = "KeyA";
  if (!session.event(key, error) || session.takeSettingsPatch() != "{\"seen\":true}")
    return fail(7);
  key.code = "PatchParity";
  if (!session.event(key, error) ||
      session.takeSettingsPatch() != R"({"a":{"new":true},"dup":2,"z":null})")
    return fail(107);
  key.code = "KeyA";
  int32_t delay = 0;
  if (!session.render(out.Get(), 1, delay, error) || delay != 70)
    return fail(8);
  ctx->CopyResource(read.Get(), out.Get());
  D3D11_MAPPED_SUBRESOURCE map{};
  if (FAILED(ctx->Map(read.Get(), 0, D3D11_MAP_READ, 0, &map)))
    return fail(9);
  auto rgb = static_cast<unsigned char *>(map.pData);
  bool valid = rgb[0] == 255 && (rgb[1] == 127 || rgb[1] == 128) && rgb[2] == 0 && rgb[3] == 255;
  if (!valid)
    std::cerr << int(rgb[0]) << "," << int(rgb[1]) << "," << int(rgb[2]) << "," << int(rgb[3])
              << std::endl;
  ctx->Unmap(read.Get(), 0);
  if (!valid)
    return fail(10);
  session.stop();
  require(!session.dataMetrics(), "retired session retained data-worker metrics");
  if (!session.start(device.Get(), dll.parent_path(), dll.filename(), 32, 16, "{\"hang\":true}",
                     error))
    return fail(11);
  if (session.render(out.Get(), 2, delay, error) || session.active() ||
      error.find("timed out") == std::string::npos ||
      error.find("last_phase=PluginRender") == std::string::npos)
    return fail(12);
  if (!session.start(device.Get(), dll.parent_path(), dll.filename(), 32, 16, "{\"exit\":true}",
                     error))
    return fail(13);
  if (session.render(out.Get(), 3, delay, error) || session.active() ||
      error.find("exited (83)") == std::string::npos ||
      error.find("worker_exit=0x53") == std::string::npos || session.renderTimedOut())
    return fail(14);

  if (session.start(device.Get(), dll.parent_path(), dll.filename(), 32, 16,
                    "{\"hangInitialize\":true}", error) ||
      error.find("operation=Initialize") == std::string::npos ||
      error.find("last_phase=PluginCreate") == std::string::npos ||
      error.find("LoadDll:") == std::string::npos)
    return fail(18);
  std::cout << error << '\n';

  const auto root = fs::temp_directory_path() /
                    (L"Action75WorkerNestedTest-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                     std::to_wstring(GetTickCount64()));
  if (!fs::create_directory(root))
    return fail(16);
  TestDirectory fixture{fs::path(LR"(\\?\)" + root.native())};
  const auto nested = fs::path(std::wstring(91, L'a')) / std::wstring(91, L'b') /
                      std::wstring(60, L'c') / L"wallpaper.dll";
  const auto module = fixture.path / nested;
  fs::create_directories(module.parent_path());
  fs::copy_file(dll, module);
  if (!session.start(device.Get(), root, nested, 32, 16, "{}", error) ||
      !session.render(out.Get(), 4, delay, error) || delay != 70)
    return fail(17);
  session.stop();
  // Reproduce a scanner temporarily denying reads, using a private pack.
  const auto asset = fixture.path / L"tiles.dds";
  std::ofstream(asset).put('x');
  auto lockAsset = [&] {
    HANDLE file = CreateFileW(asset.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    require(file != INVALID_HANDLE_VALUE, "lock staged source");
    return file;
  };
  std::thread release([file = lockAsset()] { Sleep(450); CloseHandle(file); });
  const bool recovered = session.start(device.Get(), root, nested, 32, 16, "{}", error);
  release.join();
  if (!recovered || session.diagnosticSummary().find("last_busy_source=pack/tiles.dds") == std::string::npos)
    return fail(40);
  session.stop();
  HANDLE held = lockAsset();
  HANDLE interrupt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  require(interrupt != nullptr, "create cancellation event");
  std::thread cancelCopy([interrupt] { Sleep(200); SetEvent(interrupt); });
  const auto copyStart = GetTickCount64();
  const bool copied = session.start(device.Get(), root, nested, 32, 16, "{}", error, interrupt);
  cancelCopy.join();
  CloseHandle(interrupt);
  if (copied || error != "Wallpaper selection cancelled" || GetTickCount64() - copyStart > 1600)
    return fail(41);
  const bool busy = !session.start(device.Get(), root, nested, 32, 16, "{}", error);
  CloseHandle(held);
  if (!busy || error.find("Open staged source (Win32 32)") == std::string::npos ||
      error.find("stage_wait_ms=2000 source=pack/tiles.dds") == std::string::npos)
    return fail(42);
  // LockFile allows GENERIC_READ + FILE_SHARE_READ to open the asset. The
  // first failure then comes from ReadFile, possibly after earlier blocks.
  std::ofstream(asset, std::ios::binary).write(std::string(192 * 1024, 'x').data(), 192 * 1024);
  auto lockByte = [&](DWORD offset) {
    HANDLE file = CreateFileW(asset.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    require(file != INVALID_HANDLE_VALUE && LockFile(file, offset, 0, 1, 0), "lock staged range");
    return file;
  };
  for (DWORD offset : {0UL, 65536UL}) {
    std::thread unlock([file = lockByte(offset), offset] {
      Sleep(450);
      UnlockFile(file, offset, 0, 1, 0);
      CloseHandle(file);
    });
    const bool ok = session.start(device.Get(), root, nested, 32, 16, "{}", error);
    unlock.join();
    const auto detail = session.diagnosticSummary();
    if (!ok || detail.find("last_busy_op=Read last_busy_offset=" + std::to_string(offset)) == std::string::npos ||
        !session.render(out.Get(), 4, delay, error))
      return fail(43);
    session.stop();
  }
  HANDLE byte = lockByte(65536);
  interrupt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  require(interrupt != nullptr, "create read cancellation event");
  std::thread cancelRead([interrupt] { Sleep(200); SetEvent(interrupt); });
  const auto readStart = GetTickCount64();
  const bool cancelledRead = session.start(device.Get(), root, nested, 32, 16, "{}", error, interrupt);
  cancelRead.join();
  CloseHandle(interrupt);
  if (cancelledRead || error != "Wallpaper selection cancelled" || GetTickCount64() - readStart > 1600)
    return fail(44);
  const bool lockedRead = !session.start(device.Get(), root, nested, 32, 16, "{}", error);
  UnlockFile(byte, 65536, 0, 1, 0);
  CloseHandle(byte);
  if (!lockedRead || error.find("Read staged source (Win32 33)") == std::string::npos ||
      error.find("stage_wait_ms=2000 source=pack/tiles.dds offset=65536") == std::string::npos)
    return fail(45);
  // An unbound composition surface needs neither a window nor a desktop switch.
  // A timed-out render must never leave its response available for the next event.
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDXGIAdapter> adapter;
  DXGI_ADAPTER_DESC info{};
  HANDLE surface = nullptr;
  if (FAILED(device.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) ||
      FAILED(adapter->GetDesc(&info)))
    return fail(21);
  auto startComposition = [&](const char *settings) {
    if (FAILED(DCompositionCreateSurfaceHandle(0x0003, nullptr, &surface)))
      return false;
    const bool started = session.startComposition(info.AdapterLuid, surface, dll.parent_path(),
        dll.filename(), 32, 16, settings, error, false, 15000);
    CloseHandle(surface);
    return started;
  };
  auto startDelayed = [&](const char *marker, DWORD budget, DWORD grace, HANDLE cancel = nullptr) {
    const auto tag = fixture.path / marker;
    std::ofstream(tag).put('x');
    require(SUCCEEDED(DCompositionCreateSurfaceHandle(0x0003, nullptr, &surface)), "test surface");
    const bool ok = session.startComposition(info.AdapterLuid, surface, root, nested,
        32, 16, "{}", error, false, budget, cancel, grace);
    CloseHandle(surface);
    fs::remove(tag);
    return ok;
  };
  if (!startDelayed("slow-init", 3000, 8000) ||
      session.diagnosticSummary().find("init_grace_ms=8000") == std::string::npos)
    return fail(43);
  session.stop();
  if (startDelayed("hang-init", 3000, 8000) || !session.initializationTimedOutInPlugin() ||
      error.find("deadline_ms=3000") == std::string::npos || error.find("init_grace_ms") != std::string::npos)
    return fail(44);
  if (startDelayed("slow-init", 3000, 500) || !session.initializationTimedOutInPlugin() ||
      error.find("deadline_ms=3500") == std::string::npos)
    return fail(45);
  // A slow Event owns the same mailbox as Render. A conflicting request
  // cannot overwrite it, and a patch is visible only after completion.
  if (!startDelayed("slow-event", 3000, 0))
    return fail(60);
  const auto eventStart = GetTickCount64();
  if (!session.event(key, error, true) || !session.eventPending() || session.renderPending() ||
      GetTickCount64() - eventStart > 120 || !session.takeSettingsPatch().empty())
    return fail(61);
  HRESULT ignoredPresent = S_OK;
  if (session.event(key, error) || !session.hitTest(0.2f, 0, hit, error) || hit ||
      session.renderComposition(4, delay, NativePluginSession::CompositionFrame::Interactive,
                                ignoredPresent, error) || !session.eventPending() || !session.active())
    return fail(62);
  uint32_t finishedType = 0;
  const HANDLE responseWake = session.pendingWakeHandle();
  require(responseWake && session.pendingWakeHandle() == responseWake &&
          WaitForSingleObject(responseWake, 1000) == WAIT_OBJECT_0, "missing event reply wake");
  session.consumePendingWake(responseWake);
  // An auto-reset response is consumed once. Status and patch still belong
  // to the pending callback until pollEvent, including after a message wake.
  if (session.pendingWakeHandle() || !session.eventPending() || !session.takeSettingsPatch().empty() ||
      session.event(key, error) || !session.pollEvent(finishedType, error) ||
      GetTickCount64() - eventStart > 1000)
    return fail(63);
  if (finishedType != A75_KEY_DOWN || session.mailboxPending() ||
      session.takeSettingsPatch() != R"({"gain":2})" || !session.takeSettingsPatch().empty())
    return fail(64);
  session.stop();
  if (!startDelayed("slow-hit12", 3000, 0))
    return fail(76);
  const auto hitStarted = GetTickCount64();
  if (!session.hitTest(.2f, 0, hit, error, true) || hit || !session.hitTestPending() ||
      GetTickCount64() - hitStarted > 120)
    return fail(77);
  // A composition render cannot overwrite or terminate a pending HitTest.
  // This is the same ownership contract already required for pending Event.
  if (session.renderComposition(4, delay, NativePluginSession::CompositionFrame::Interactive,
                                ignoredPresent, error) || !session.hitTestPending() || !session.active() ||
      session.event(key, error))
    return fail(78);
  while (session.hitTestPending()) {
    Sleep(15);
    if (!session.pollHitTest(error) || GetTickCount64() - hitStarted > 1000)
      return fail(79);
  }
  if (!session.hitTest(.75f, 0, hit, error) || hit ||
      !session.hitTest(.4f, 0, hit, error) || !hit ||
      !session.renderComposition(4, delay, NativePluginSession::CompositionFrame::Validate,
                                 ignoredPresent, error) || session.mailboxPending())
    return fail(80);
  std::cout << "Composition HitTest fail-open and render/event mailbox preflight passed\n";
  session.stop();
  if (!startComposition(R"({"lateRender":true})"))
    return fail(22);
  HRESULT present = S_OK;
  if (session.renderComposition(5, delay, NativePluginSession::CompositionFrame::Present,
                                present, error) ||
      error.find("timed out") == std::string::npos ||
      error.find("last_phase=PluginRender") == std::string::npos ||
      error.find("deadline_ms=2000") == std::string::npos ||
      session.active() || session.exitHandle() || session.workerPid() ||
      session.compositionDeviceLost() || session.compositionDeviceUnsupported())
    return fail(23);
  if (session.event(key, error) || error != "Wallpaper worker is inactive")
    return fail(24);
  // First key triggers a 2.3 s lazy pipeline. The playback thread must be
  // available between polls, and no other request may overwrite that render.
  if (!session.renderTimedOut() || !startComposition(R"({"lateRender":true})") ||
      session.renderTimedOut() || !session.event(key, error))
    return fail(46);
  auto tick = [&] {
    return session.renderComposition(5, delay, NativePluginSession::CompositionFrame::Interactive,
                                     present, error);
  };
  const auto first = GetTickCount64();
  if (!tick() || !session.renderPending() || GetTickCount64() - first > 500 ||
      present != DXGI_ERROR_WAS_STILL_DRAWING || session.event(key, error) ||
      !session.hitTest(0.2f, 0, hit, error) || hit || !session.renderPending())
    return fail(47);
  while (session.renderPending()) {
    Sleep(15);
    if (!tick() || GetTickCount64() - first > 9000)
      return fail(48);
  }
  if (delay != 70 || session.diagnosticSummary().find("frame_replies=1") == std::string::npos ||
      session.diagnosticSummary().find("render_grace_ms=6000") == std::string::npos ||
      !session.event(key, error))
    return fail(49);
  // The allowance cannot be acquired again by repeating input.
  const auto second = GetTickCount64();
  while (tick()) {
    if (!session.renderPending() || GetTickCount64() - second > 3600)
      return fail(50);
    Sleep(15);
  }
  if (session.renderPending() || !session.renderTimedOut() || session.active() ||
      error.find("deadline_ms=2000") == std::string::npos)
    return fail(51);
  // Inject removal only on a private software device in the Worker.
  if (driver == D3D_DRIVER_TYPE_WARP) {
    if (!startComposition(R"({"removeDevice":true})"))
      return fail(25);
    if (session.renderComposition(6, delay, NativePluginSession::CompositionFrame::Validate,
                                  present, error) ||
        session.active() || !session.compositionDeviceLost() ||
        session.compositionDeviceUnsupported() || error.find("timed out") != std::string::npos)
      return fail(26);
    const auto worker = session.deviceRemoval();
    if (worker.source != action75::DeviceRemoval::Source::Worker ||
        worker.adapter != action75::DeviceRemoval::luid(info.AdapterLuid) || !FAILED(worker.reason) ||
        worker.diagnostic().find("host_removed_reason") != std::string::npos)
      return fail(81);
    std::cout << "Software worker retired: " << worker.diagnostic() << '\n';
  }

  ComPtr<ID3D12Device> shared;
  if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&shared))) ||
      !session.start12(shared.Get(), dll.parent_path(), dll.filename(), 32, 16, "{}", error, 15000) ||
      session.compositionDeviceLost())
    return fail(27);
  // First return the texture immediately. Then deliberately hold value 4
  // until the Worker has enqueued its next submission. It must not signal 5.
  HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!ready)
    return fail(28);
  UINT64 expected = 1;
  auto handoff = [&](ID3D12Resource *, ID3D12Fence *fence, UINT64 done, std::string &) {
    if (done != expected || FAILED(fence->SetEventOnCompletion(done, ready)))
      return FrameHandoff::Failed;
    if (done == 5) {
      const auto blocked = WaitForSingleObject(ready, 100);
      if (FAILED(fence->Signal(4)) || blocked != WAIT_TIMEOUT)
        return FrameHandoff::Failed;
    }
    if (WaitForSingleObject(ready, 2000) != WAIT_OBJECT_0 || fence->GetCompletedValue() != done)
      return FrameHandoff::Failed;
    return done == 3 || SUCCEEDED(fence->Signal(done + 1)) ? FrameHandoff::Completed : FrameHandoff::Failed;
  };
  for (; expected <= 5; expected += 2) {
    if (!session.render12(7 + double(expected), delay, handoff, error) || delay != 70 ||
        !session.event(key, error)) {
      CloseHandle(ready);
      return fail(29);
    }
  }
  // Hold the return of frame 7: frame 9 can be acknowledged in the
  // mailbox but its shared texture cannot become available before signal 8.
  ComPtr<ID3D12Fence> heldFence;
  auto holdReturn = [&](ID3D12Resource *, ID3D12Fence *fence, UINT64 done, std::string &) {
    heldFence = fence;
    return done == 7 && SUCCEEDED(fence->SetEventOnCompletion(done, ready)) &&
           WaitForSingleObject(ready, 1000) == WAIT_OBJECT_0 ? FrameHandoff::Completed : FrameHandoff::Failed;
  };
  require(session.render12(10, delay, holdReturn, error) && heldFence && !session.pendingWakeHandle(),
          "hold return fence");
  expected = 9;
  auto pollHeld = [&] { return session.render12(11, delay, handoff, error, nullptr, true); };
  const auto issued = GetTickCount64();
  do {
    require(pollHeld() && session.renderPending() && GetTickCount64() - issued < 1000, "early texture return");
    if (session.diagnosticSummary().find("frame_replies=5") != std::string::npos) break;
    const auto reply = session.pendingWakeHandle();
    require(reply && WaitForSingleObject(reply, 500) == WAIT_OBJECT_0, "missing render reply wake");
    session.consumePendingWake(reply);
  } while (true);
  const auto fenceWake = session.pendingWakeHandle();
  require(fenceWake && fenceWake == session.pendingWakeHandle() &&
          WaitForSingleObject(fenceWake, 20) == WAIT_TIMEOUT && heldFence->GetCompletedValue() == 7,
          "unexpected fence wake");
  session.consumePendingWake(fenceWake); // A wake is only a hint, not texture ownership.
  require(pollHeld() && session.renderPending() && session.pendingWakeHandle() == fenceWake &&
          SUCCEEDED(heldFence->Signal(8)) && WaitForSingleObject(fenceWake, 1000) == WAIT_OBJECT_0,
          "missing shared fence wake");
  session.consumePendingWake(fenceWake);
  require(pollHeld() && !session.renderPending() && !session.pendingWakeHandle() &&
          heldFence->GetCompletedValue() == 10, "fence wake did not complete exactly one handoff");
  heldFence.Reset();
  session.stop();
  // A shared Render poll must retain its original handoff. Neither a second
  // Event nor a synchronous Render may write the outstanding mailbox, and
  // every completed frame returns exactly one monotonically increasing value.
  const auto shortRender = fixture.path / "short-render";
  std::ofstream(shortRender).put('x');
  const bool sharedStarted = session.start12(shared.Get(), root, nested, 32, 16, "{}", error, 15000);
  fs::remove(shortRender);
  if (!sharedStarted) { CloseHandle(ready); return fail(65); }
  expected = 1;
  unsigned returned = 0;
  auto returnFrame = [&](ID3D12Resource *, ID3D12Fence *fence, UINT64 done, std::string &) {
    if (done != expected || FAILED(fence->SetEventOnCompletion(done, ready)) ||
        WaitForSingleObject(ready, 1000) != WAIT_OBJECT_0 || fence->GetCompletedValue() != done ||
        FAILED(fence->Signal(done + 1)))
      return FrameHandoff::Failed;
    expected += 2;
    ++returned;
    return FrameHandoff::Completed;
  };
  key.x = key.y = .5f;
  if (!session.render12(10, delay, returnFrame, error) || !session.event(key, error)) {
    CloseHandle(ready); return fail(66);
  }
  const auto beginShared = GetTickCount64();
  if (!session.render12(11, delay, returnFrame, error, nullptr, true) || !session.renderPending() ||
      returned != 1 || GetTickCount64() - beginShared > 120 || session.event(key, error) ||
      session.render12(12, delay, returnFrame, error) || !session.renderPending()) {
    CloseHandle(ready); return fail(67);
  }
  while (session.renderPending()) {
    Sleep(15);
    if (!session.render12(13, delay, returnFrame, error, nullptr, true) || GetTickCount64() - beginShared > 1000) {
      CloseHandle(ready); return fail(68);
    }
  }
  key.type = A75_KEY_UP;
  if (returned != 2 || expected != 5 || !session.event(key, error) ||
      !session.render12(14, delay, returnFrame, error) || returned != 3 || expected != 7) {
    CloseHandle(ready); return fail(69);
  }
  // Hold the acknowledged shared frame at the host copy seam. An input
  // or another synchronous Render must not overwrite its mailbox. This
  // exercises the pending stage after the real worker has already replied.
  session.stop();
  if (!session.start12(shared.Get(), root, nested, 32, 16, "{}", error, 15000)) {
    CloseHandle(ready); return fail(70);
  }
  unsigned calls = 0;
  auto deferredCopy = [&](ID3D12Resource *, ID3D12Fence *fence, UINT64 done, std::string &) {
    if (done != 1 || fence->GetCompletedValue() != done)
      return FrameHandoff::Failed;
    if (++calls == 1)
      return FrameHandoff::Pending;
    return SUCCEEDED(fence->Signal(done + 1)) ? FrameHandoff::Completed : FrameHandoff::Failed;
  };
  const auto startedCopy = GetTickCount64();
  do {
    if (!session.render12(20, delay, deferredCopy, error, nullptr, true) ||
        GetTickCount64() - startedCopy > 1000) {
      CloseHandle(ready); return fail(71);
    }
    if (!calls) Sleep(10);
  } while (!calls);
  if (!session.renderPending() || !session.mailboxPending() || session.pendingWakeHandle() || calls != 1 ||
      session.event(key, error) || session.render12(21, delay, deferredCopy, error) ||
      session.diagnosticSummary().find("frame_replies=1") == std::string::npos ||
      !session.render12(22, delay, deferredCopy, error, nullptr, true) ||
      session.renderPending() || calls != 2 || delay != 70 || !session.event(key, error)) {
    CloseHandle(ready); return fail(72);
  }
  // A stalled host copy deadline must expire once, rather than restarting
  // on every poll and leaving the worker waiting for a return fence.
  auto stuckCopy = [](ID3D12Resource *, ID3D12Fence *fence, UINT64 done, std::string &) {
    return done == 3 && fence->GetCompletedValue() == done ? FrameHandoff::Pending : FrameHandoff::Failed;
  };
  const auto stalledCopy = GetTickCount64();
  while (session.render12(23, delay, stuckCopy, error, nullptr, true)) {
    if (!session.renderPending() || GetTickCount64() - stalledCopy > 2000) {
      CloseHandle(ready); return fail(73);
    }
    Sleep(15);
  }
  const auto stalledElapsed = GetTickCount64() - stalledCopy;
  if (session.active() || session.renderPending() || stalledElapsed < 900 || stalledElapsed > 2000 ||
      error.find("host fence") == std::string::npos) {
    CloseHandle(ready); return fail(74);
  }
  std::cout << "Shared post-reply pending copy ownership and bounded host fence timeout ("
            << stalledElapsed << " ms) passed\n";
  CloseHandle(ready);
  session.stop();
  // The composition queue owns its own D3D12 device. Trigger removal on
  // that private WARP device only, never the test host's D3D11 device.
  if (driver == D3D_DRIVER_TYPE_WARP) {
    if (!startComposition("{}"))
      return fail(82);
    auto chain = session.compositionOutput();
    ComPtr<ID3D12Device5> warp;
    if (!chain || !chain->device() || chain->adapterLuid != action75::DeviceRemoval::luid(info.AdapterLuid) ||
        FAILED(chain->device()->QueryInterface(IID_PPV_ARGS(&warp))))
      return fail(83);
    warp->RemoveDevice();
    const auto reason = warp->GetDeviceRemovedReason();
    if (!FAILED(reason) || WaitForSingleObject(chain->removedEvent, 2000) != WAIT_OBJECT_0 ||
        FAILED(device->GetDeviceRemovedReason()))
      return fail(84);
    session.stop();
    chain.reset();
    warp.Reset();
    session.stop();
    const auto removal = session.deviceRemoval();
    std::cout << "Software composition retired: " << removal.diagnostic() << '\n';
    if (removal.source != action75::DeviceRemoval::Source::Composition || removal.reason != reason ||
        removal.adapter != action75::DeviceRemoval::luid(info.AdapterLuid) ||
        removal.diagnostic().find("host_removed_reason=0x") == std::string::npos)
      return fail(85);
  }
  std::cout
      << "isolated render, events, write denial, hit test, patch, timeout, early exit, long entry, "
         "late reply and DX12 fence handoff passed\n";
  return 0;
}
