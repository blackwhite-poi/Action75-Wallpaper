#include "NativePath.h"
#include "BoundedText.h"
#include "BasicKeyFeedback.h"
#include "WallpaperEnglish.h"
#include "Diagnostics.h"
#include "DisplayGuard.h"
#include "DesktopWallpaperLayer.h"
#include "DesktopRecovery.h"
#include "EffectPalette.h"
#include "ExpiredRequests.h"
#include "EffekseerBackend.h"
#include "FrameLatencyGuard.h"
#include "LoadMemory.h"
#include "FramePacer.h"
#include "FrameCommit.h"
#include "StaticMediaPresentation.h"
#include "SelectionCommit.h"
#include "WindowPresenter.h"
#include "IpcServer.h"
#include "InputRelay.h"
#include "GameInputPreference.h"
#include "KeyboardTaskbar.h"
#include "BuiltInDataScene.h"
#include "MonitorSelection.h"
#include "Dx12Output.h"
#include "Dx12PresentCounters.h"
#include "Action75Wallpaper.h"
#include "SceneWorker.h"
#include "PackSettings.h"
#include "PerfStats.h"
#include "PlayerConfig.h"
#include "PreviewStream.h"
#include "PreviewMirror.h"
#include "LiveFrames.h"
#include "MediaUnderlay.h"
#include "RawKeyboard.h"
#include "RuntimeIdentity.h"
#include "TrayMenu.h"
#include "WallpaperCatalog.h"
#include "WallpaperExecutionPolicy.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <deque>
#include <dbt.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <psapi.h>
#include <shellapi.h>
#include <sstream>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#include <windows.h>
#include <windowsx.h>
#include <wincodec.h>
#include <wtsapi32.h>
#include <cwctype>

namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace action75;
constexpr UINT CommandMessage = WM_APP + 31, TrayMessage = WM_APP + 32;
constexpr UINT_PTR CloseTimer = 97, KeyboardZOrderTimer = 98;
constexpr UINT_PTR MonitorTopologyTimer = 99;
constexpr UINT_PTR PreviewReaderTimer = 100, MediaPollTimer = 101, MediaVideoTimer = 102;
constexpr auto MonitorDisconnectGrace = std::chrono::milliseconds(1500);
constexpr DWORD Dx12InitializeMs = 15000;
// Async playback and isolated import trials share the same conditional allowance.
// A legacy synchronous IPC caller cannot poll or cancel a long-running selection.
constexpr DWORD Dx12SelectionGraceMs = 8000;
constexpr int ExitHotkey = 0x0A75;
static const UINT QuitSessionMessage = RegisterWindowMessageW(L"Action75.QuitSession");
static const UINT ClaimShortcutMessage = RegisterWindowMessageW(L"Action75.ClaimExitShortcut");
struct WindowNotification {
  const wchar_t *marker;
  UINT message;
  bool delivered = false;
};
static BOOL CALLBACK notifyMarkedWindow(HWND hwnd, LPARAM parameter) {
  auto &notice = *reinterpret_cast<WindowNotification *>(parameter);
  if (GetPropW(hwnd, notice.marker) && PostMessageW(hwnd, notice.message, 0, 0))
    notice.delivered = true;
  return TRUE;
}
static bool notifyManager(const std::wstring &endpoint, UINT message) {
  const auto marker = endpoint + L"-ManagerWindow";
  WindowNotification notice{marker.c_str(), message};
  EnumWindows(notifyMarkedWindow, reinterpret_cast<LPARAM>(&notice));
  return notice.delivered;
}
static std::string utf8(const std::wstring &s) {
  if (s.empty())
    return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr,
                              nullptr);
  std::string r(n, 0);
  WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), r.data(), n, nullptr,
                      nullptr);
  return r;
}
static bool processElevated() {
  static const bool elevated = [] {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
      throw std::runtime_error("Cannot open player token");
    TOKEN_ELEVATION value{};
    DWORD length = 0;
    const bool queried = GetTokenInformation(token, TokenElevation, &value, sizeof(value), &length);
    CloseHandle(token);
    if (!queried || length != sizeof(value))
      throw std::runtime_error("Cannot verify player elevation");
    return value.TokenIsElevated != 0;
  }();
  return elevated;
}
static std::wstring wide(const std::string &s) {
  if (s.empty())
    return {};
  int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()),
                              nullptr, 0);
  if (!n)
    throw std::runtime_error("Invalid UTF-8");
  std::wstring r(n, 0);
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), r.data(),
                      n);
  return r;
}
static void stdoutJson(const json &result) {
  std::string text = result.dump() + "\n";
  DWORD count = 0;
  HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
  if (out && out != INVALID_HANDLE_VALUE)
    WriteFile(out, text.data(), static_cast<DWORD>(text.size()), &count, nullptr);
}
static json readJson(const fs::path &file) {
  return json::parse(readBoundedText(file, 1024 * 1024, "JSON file exceeds size limit"));
}
static GpuPreference requestedGpu(const fs::path &root) {
  try {
    if (readJson(root / L"data/app-settings.json").value("gpuPreference", std::string{}) ==
        "integrated")
      return GpuPreference::Integrated;
  } catch (const std::exception &) {
    // Older installations and unconfigured players use the default preference.
  }
  return GpuPreference::Discrete;
}
static float normalizedEffectHue(const std::vector<EffectRgb> &resolvedColors, float hue) {
  return resolvedColors.size() == 1 ? hue : 0;
}
static void writeJson(const fs::path &file, const json &document) {
  fs::create_directories(file.parent_path());
  auto temporary = file;
  temporary += L".tmp";
  {
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    std::string contents = document.dump(2);
    out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    out.close();
    if (!out)
      throw std::runtime_error("Cannot save settings");
  }
  if (!MoveFileExW(temporary.c_str(), file.c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    throw std::runtime_error("Cannot atomically replace settings");
}
static fs::path defaultRoot() {
  wchar_t file[32768];
  DWORD count = GetModuleFileNameW(nullptr, file, 32768);
  fs::path dir = fs::path(std::wstring(file, count)).parent_path();
  for (int n = 0; n < 5; ++n, dir = dir.parent_path())
    if (fs::exists(dir / L"existing-resources/finalmouse/action75-ue-keymap.json"))
      return dir;
  throw std::runtime_error("Project root not found; use --root");
}
enum class TestWindow { None, Native, Shared };
struct Options {
  fs::path root, stateDir;
  std::wstring pipe, rootEndpoint;
  fs::path executionPolicyRoot;
  std::string command, executionPolicyCommand;
  const fs::path &policyRoot() const noexcept {
    return importTrial ? executionPolicyRoot : root;
  }
  fs::path policyStateDir() const {
    if (importTrial)
      return executionPolicyRoot.empty() ? fs::path{} : executionPolicyRoot / L"data";
    // Private preview state must not fork the user's approved revisions.
    return previewStream ? root / L"data" : stateDir;
  }
  std::string trialRevision() const {
    return importTrial ? root.filename().u8string() : std::string{};
  }
  bool selfTest = false, headless = false, probe = false, hardwareHeadless = false,
       perfStats = false, dx12PresentStats = false;
  bool preferVolumeAtlas = false, backdropCopy = true;
  bool qaNoBuiltinReuse = false;
  bool importTrial = false, integratedTrial = false;
  bool previewStream = false;
  DWORD previewFollow = 0;
  std::shared_ptr<void> trialCancel;
  bool explicitPipe = false;
  TestWindow testWindow = TestWindow::None;
};
static Options options() {
  Options o;
  int argc = 0;
  LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  for (int i = 1; i < argc; ++i) {
    std::wstring arg = argv[i];
    auto value = [&]() {
      if (++i >= argc)
        throw std::runtime_error("Missing argument");
      return std::wstring(argv[i]);
    };
    if (arg == L"--root")
      o.root = value();
    else if (arg == L"--state-dir")
      o.stateDir = value();
    else if (arg == L"--pipe") {
      o.pipe = value();
      o.explicitPipe = true;
    } else if (arg == L"--command")
      o.command = utf8(value());
    else if (arg == L"--execution-policy-command")
      o.executionPolicyCommand = utf8(value());
    else if (arg == L"--execution-policy-root")
      o.executionPolicyRoot = value();

    else if (arg == L"--self-test")
      o.selfTest = true;
    else if (arg == L"--headless-test")
      o.headless = true;
    else if (arg == L"--qa-no-builtin-reuse")
      o.qaNoBuiltinReuse = true;
    else if (arg == L"--headless-hardware")
      o.hardwareHeadless = true;
    else if (arg == L"--preview-follow")
      o.previewFollow = std::stoul(value());
    else if (arg == L"--preview-stream")
      o.previewStream = true;
    else if (arg == L"--headless-window") {
      const auto route = value();
      if (route == L"native")
        o.testWindow = TestWindow::Native;
      else if (route == L"shared")
        o.testWindow = TestWindow::Shared;
      else
        throw std::runtime_error("Unknown diagnostic DX12 output route");
    }
    else if (arg == L"--perf-stats")
      o.perfStats = true;
    else if (arg == L"--dx12-present-stats")
      o.dx12PresentStats = true;
    else if (arg == L"--probe")
      o.probe = true;
    else if (arg == L"--integrated-gpu")
      o.integratedTrial = true;
    else if (arg == L"--import-trial")
      o.importTrial = true;
    else if (arg == L"--volume-atlas")
      o.preferVolumeAtlas = true;
    else if (arg == L"--shader-backdrop")
      o.backdropCopy = false;
    else
      throw std::runtime_error("Unknown command-line option");
  }
  LocalFree(argv);
  if (!o.executionPolicyCommand.empty() &&
      (!o.command.empty() || o.headless || o.importTrial || o.previewStream || o.probe || o.selfTest))
    throw std::runtime_error("Execution policy command cannot launch a player");
  if (!o.executionPolicyRoot.empty() && !o.importTrial)
    throw std::runtime_error("Execution policy root is only used for a managed import trial");
  if (!o.executionPolicyRoot.empty())
    o.executionPolicyRoot = nativeAbsolutePath(o.executionPolicyRoot);

  if (o.qaNoBuiltinReuse) {
    wchar_t desktop[128]{};
    if (!o.headless || o.importTrial || o.previewStream || o.probe || o.selfTest ||
        !o.command.empty() || o.root.empty() || o.stateDir.empty() || !o.explicitPipe ||
        !GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME,
                                   desktop, sizeof(desktop), nullptr) ||
        std::wstring_view(desktop).find(L"Action75MemQA-") != 0)
      throw std::runtime_error("Builtin reuse A/B requires an isolated diagnostic desktop and explicit private runtime");
  }
  if (o.previewFollow && !o.previewStream)
    throw std::runtime_error("Preview follow requires a private preview stream");
  if (o.previewStream && (!o.headless || o.testWindow != TestWindow::None ||
                          o.importTrial || o.probe || o.selfTest || !o.command.empty()))
    throw std::runtime_error("Preview stream requires an isolated offscreen player");
  if (o.testWindow != TestWindow::None) {
    wchar_t desktop[128]{};
    if (!o.headless || !o.hardwareHeadless || o.importTrial ||
        !GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME,
                                   desktop, sizeof(desktop), nullptr) ||
        std::wstring_view(desktop).find(L"Action75MemQA-") != 0)
      throw std::runtime_error("Window tests require an isolated Action75MemQA desktop");
  }
  if (o.integratedTrial && !o.importTrial)
    throw std::runtime_error("--integrated-gpu applies only to --import-trial");
  if (o.importTrial) {
    if (o.root.empty())
      throw std::runtime_error("Wallpaper import trial requires a staging directory");
    o.root = fs::absolute(o.root).lexically_normal();
    // Staging adds two library directories and a revision to the chosen path.
    // Keep every manifest and asset lookup in the same extended namespace.
    o.root = nativeAbsolutePath(o.root);
    o.stateDir = o.root / L"trial-state";
    // Standalone probes and older managers may not provide a cancellation event.
    const auto revision = o.root.filename();
    if (validImportedRevision(revision.u8string())) {
      const auto name = L"Local\\Action75.ImportCancel." + revision.wstring();
      if (auto event = OpenEventW(SYNCHRONIZE, FALSE, name.c_str()))
        o.trialCancel = std::shared_ptr<void>(event, CloseHandle);
    }
    o.headless = true;
    return o;
  }
  if (o.root.empty())
    o.root = defaultRoot();
  o.root = fs::absolute(o.root).lexically_normal();
  o.rootEndpoint = installationEndpoint(o.root);
  if (!o.explicitPipe)
    o.pipe = o.rootEndpoint;
  if (o.stateDir.empty())
    o.stateDir = o.root / L"data";
  if (o.headless && (!o.explicitPipe || o.pipe.empty() ||
                     _wcsicmp(o.pipe.c_str(), L"Action75NativePlayer") == 0))
    throw std::runtime_error("Headless tests require an isolated --pipe name");
  if (o.headless && o.stateDir == o.root / L"data")
    throw std::runtime_error("Headless tests require an isolated --state-dir");
  if (o.previewStream && _wcsicmp(o.pipe.c_str(), o.rootEndpoint.c_str()) == 0)
    throw std::runtime_error("Preview requires a dedicated endpoint");
  return o;
}

static json commandForRuntime(const Options &options) {
  auto request = json::parse(options.command);
  if (!request.is_object())
    throw std::runtime_error("Expected JSON object");
  if (request.contains("expectedRuntimeRoot") &&
      !matchesRuntimeRoot(fs::u8path(request.at("expectedRuntimeRoot").get<std::string>()),
                          options.rootEndpoint))
    throw std::runtime_error("Player directory changed");
  const auto root = utf8(options.root.wstring());
  request["expectedRuntimeRoot"] = root;
  const bool queryingStatus = request.at("action") == "status";
  const auto verifiedPid = [&](const json &reply) {
    const auto &status = reply.at("result");
    if (!matchesRuntimeRoot(fs::u8path(status.at("runtimeRoot").get<std::string>()),
                            options.rootEndpoint))
      throw std::runtime_error("Player directory changed");
    const auto pid = status.at("playerPid").get<DWORD>();
    if (!pid)
      throw std::runtime_error("Invalid player identity");
    return pid;
  };

  DWORD peer = 0;
  if (options.explicitPipe && !queryingStatus) {
    const auto proof = sendCommand(options.pipe, {{"action", "status"}, {"expectedRuntimeRoot", root}});
    if (!proof.value("ok", false))
      return proof;
    peer = verifiedPid(proof);
  }
  auto reply = sendCommand(options.pipe, request, peer);
  if (queryingStatus && reply.value("ok", false))
    verifiedPid(reply);
  return reply;
}
// Insert the wallpaper directly above the keyboard's taskbar. Keep the rest of
// Explorer's z-order, including the primary taskbar and its popups.
static void keepKeyboardAboveTaskbar(HWND wallpaper) {
  if (!IsWindowVisible(wallpaper))
    return;
  const auto monitor = MonitorFromWindow(wallpaper, MONITOR_DEFAULTTONULL);
  MONITORINFO info{sizeof(info)};
  RECT output{};
  if (!monitor || !GetMonitorInfoW(monitor, &info) || (info.dwFlags & MONITORINFOF_PRIMARY) ||
      !GetWindowRect(wallpaper, &output) || !EqualRect(&output, &info.rcMonitor))
    return;

  auto candidate = GetWindow(wallpaper, GW_HWNDPREV);
  for (int index = 0; candidate && index < 96; ++index) {
    if (IsWindowVisible(candidate) &&
        MonitorFromWindow(candidate, MONITOR_DEFAULTTONULL) == monitor) {
      wchar_t name[64]{};
      if (GetClassNameW(candidate, name, static_cast<int>(std::size(name))) &&
          std::wcscmp(name, L"Shell_SecondaryTrayWnd") == 0) {
        RECT bar{}, overlap{};
        if (GetWindowRect(candidate, &bar) && IntersectRect(&overlap, &output, &bar)) {
          const auto aboveTaskbar = GetWindow(candidate, GW_HWNDPREV);
          SetWindowPos(wallpaper, aboveTaskbar ? aboveTaskbar : HWND_TOPMOST, 0, 0, 0, 0,
                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
          return;
        }
      }
    }
    candidate = GetWindow(candidate, GW_HWNDPREV);
  }
}
struct ImportedPlayback {
  std::string lastSuccessful, attempted;
};
static fs::path importedPlaybackFile(const fs::path &stateDir, const std::string &id) {
  if (!PackSettingsStore::validPackId(id))
    throw std::runtime_error("Invalid wallpaper ID");
  return stateDir / L"wallpaper-versions" / fs::u8path(id + ".json");
}
static ImportedPlayback readImportedPlayback(const fs::path &stateDir, const std::string &id) {
  const auto file = importedPlaybackFile(stateDir, id);
  if (!fs::exists(file))
    return {};
  const auto document = readJson(file);
  if (document.value("version", 0) != 1)
    throw std::runtime_error("Invalid imported wallpaper playback record");
  ImportedPlayback playback{document.at("lastSuccessfulRevision").get<std::string>(),
                            document.value("attemptedRevision", std::string())};
  if (!validImportedRevision(playback.lastSuccessful) ||
      (!playback.attempted.empty() && !validImportedRevision(playback.attempted)))
    throw std::runtime_error("Invalid imported wallpaper revision");
  return playback;
}
static void writeImportedPlayback(const fs::path &stateDir, const std::string &id,
                                  const ImportedPlayback &playback) {
  writeJson(importedPlaybackFile(stateDir, id),
            {{"version", 1}, {"lastSuccessfulRevision", playback.lastSuccessful},
             {"attemptedRevision", playback.attempted}});
}
using CatalogScan = std::shared_future<std::shared_ptr<WallpaperCatalogSnapshot>>;

struct CommandCall {
  json request;
  json response;
  CatalogScan legacyCatalogWait;
  ULONGLONG deadline;
  std::promise<void> delivered;
  std::atomic<bool> waitingForOutput{false};
  std::future<json> testKeyReply;
  std::future<json> directSelection;
  PreviewStream *previewFence = nullptr;

  // The thread that owns this command owns its drain, including on timeout.
  void resumePreview() {
    if (auto *stream = std::exchange(previewFence, nullptr))
      stream->resumeSource(false);
  }
  ~CommandCall() { resumePreview(); }

  static json expired() {
    return {{"ok", false}, {"notDispatched", true}, {"error", "Player command expired before dispatch"}};
  }

  struct SettingsBusy : std::runtime_error {
    SettingsBusy() : std::runtime_error("壁纸正在处理上一帧，请稍后重试保存。") {}
    json reply() const {
      return {{"ok", false}, {"frameBusy", true}, {"error", "壁纸正在处理上一帧，请稍后重试。"}};
    }
  };

  // Retry only preflight rejections on the pipe thread. Each request must
  // recheck the current scene on the player thread before applying changes.
  template <class Request>
  static json withSettingsRetry(HANDLE stopping, Request &&request) {
    auto response = request();
    if (response.value("frameBusy", false)) {
      const auto until = GetTickCount64() + 250;
      do {
        if (WaitForSingleObject(stopping, 8) != WAIT_TIMEOUT)
          break;
        response = request();
      } while (response.value("frameBusy", false) && GetTickCount64() < until);
    }
    return response;
  }
};

// One serial pipe, one slot. Messages carry a generation, never a pointer
// into the pipe thread's stack. Withdrawal and claim are mutually exclusive.
class CommandMailbox {
  std::mutex mutex_;
  WPARAM generation_ = 0;
  std::shared_ptr<CommandCall> queued_;
public:
  bool post(HWND window, const std::shared_ptr<CommandCall> &call) {
    std::lock_guard lock(mutex_);
    if (queued_ || !PostMessageW(window, CommandMessage, ++generation_, 0))
      return false;
    queued_ = call;
    return true;
  }
  std::shared_ptr<CommandCall> claim(WPARAM generation) {
    std::lock_guard lock(mutex_);
    return generation == generation_ ? std::move(queued_) : nullptr;
  }
  bool withdraw(const std::shared_ptr<CommandCall> &call) {
    std::lock_guard lock(mutex_);
    if (queued_ != call)
      return false;
    queued_.reset();
    return true;
  }
};

static double clockSeconds(std::chrono::steady_clock::time_point time) noexcept {
  return std::chrono::duration<double>(time.time_since_epoch()).count();
}

// The worker stages the entire resource tree. Compare against the scene that
// actually loaded it, since listPacks can already have published a newer catalog.
using NativeResources = std::map<fs::path, std::array<LONGLONG, 4>>;
static std::optional<NativeResources> nativeResources(const fs::path &root, HANDLE cancel = nullptr) {
  NativeResources result;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
    // Match copyPack's entry bound. On any uncertainty use normal activation and validation.
    if (result.size() >= 512 || (cancel && WaitForSingleObject(cancel, 0) != WAIT_TIMEOUT))
      return std::nullopt;
    const auto &path = it->path();
    HANDLE file = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (file == INVALID_HANDLE_VALUE)
      return std::nullopt;
    FILE_BASIC_INFO basic{};
    FILE_STANDARD_INFO info{};
    const bool read = GetFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof(basic)) &&
                      GetFileInformationByHandleEx(file, FileStandardInfo, &info, sizeof(info));
    CloseHandle(file);
    if (!read || info.DeletePending || (basic.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
      return std::nullopt;
    result[path] = {basic.CreationTime.QuadPart, basic.LastWriteTime.QuadPart, basic.ChangeTime.QuadPart,
                    info.Directory ? -1 : info.EndOfFile.QuadPart};
  }
  if (ec || result.empty())
    return std::nullopt;
  return result;
}

static ExecutableLaunch launchForPack(const Pack &pack, const Options &options) {
  return resolveExecutableLaunch(pack, options.policyRoot(), options.policyStateDir(),
                                 options.trialRevision());
}
static bool launchAllowed(const ExecutableLaunch &launch, std::string &error) {
  if (launch.route == ExecutableRoute::NeedsDecision || launch.route == ExecutableRoute::Reject) {
    error = launch.error.empty() ? "Wallpaper execution decision required" : launch.error;
    return false;
  }
  return true;
}
static ExecutableLaunchPolicy nativeLaunchPolicy(const ExecutableLaunch &launch, const Options &options) {
  return {launch.route, launch.digest, launch.revision, !options.qaNoBuiltinReuse};
}

struct Scene {
  std::shared_ptr<Dx12CompositionSurface> compositionSurface;
  SceneWorker plugin;
  SceneClock timeline;
  bool hasSubmission = false;
  std::optional<NativeResources> stagedResources;
  ExecutableLaunchPolicy executionPolicy;
  std::size_t dataVariantCount = 0;

  bool load(const Pack &pack, PlayerOutput &renderer, const Options &options,
            const json &settings, std::string &error) {
    auto *device = renderer.device();
    if (pack.kind == "native") {
      const auto launch = launchForPack(pack, options);
      if (!launchAllowed(launch, error))
        return false;
      executionPolicy = nativeLaunchPolicy(launch, options);
      stagedResources = nativeResources(pack.resourceDirectory, options.trialCancel.get());
      plugin.create();
      if (auto *output = renderer.dx12()) {
        if (output->composes()) {
          compositionSurface = output->makeCompositionSurface(error);
          return compositionSurface &&
                 plugin->startComposition(output->compositionAdapter(), compositionSurface->handle(),
                                          pack.resourceDirectory, pack.nativeModule, renderer.width(),
                                          renderer.height(), settings.dump(), error, !pack.desktopOpacityControl.empty(),
                                          options.importTrial ? Dx12InitializeMs : 5000, options.trialCancel.get(),
                                          options.importTrial ? Dx12SelectionGraceMs : 0, executionPolicy);
        }
        return plugin->start12(output->device(),pack.resourceDirectory,pack.nativeModule,renderer.width(),
                               renderer.height(),settings.dump(),error,
                               options.importTrial ? Dx12InitializeMs : 5000, options.trialCancel.get(),
                               options.importTrial ? Dx12SelectionGraceMs : 0, executionPolicy);
      }
      return plugin->start(device, pack.resourceDirectory, pack.nativeModule, renderer.width(),
                           renderer.height(), settings.dump(), error, options.trialCancel.get(), executionPolicy);
    }
    // Data wallpapers use a compiled ordinary worker. No executable path or
    // code-mode toggle participates in this route. The Player remains only
    // authoritative for selection, input mapping, output and settings commit.
    try {
      const auto request=makeBuiltInDataRequest(pack,settings,options.preferVolumeAtlas,
                                                options.backdropCopy,options.headless);
      plugin.create();
      if (!plugin->startData(device,request.root,renderer.width(),renderer.height(),
                            request.payload,error,options.trialCancel.get()))
        return false;
      // Initialization loads every descriptor effect or fails atomically.
      // Keep the accepted count with this scene, not the mutable catalog.
      dataVariantCount = pack.kind == "effekseer" ? pack.effects.size() : 0;
      return true;
    } catch(const std::exception& e) {
      error=e.what();
      return false;
    }
  }

  bool empty() const noexcept { return !plugin; }

  // Finish only a previously issued frame while paused/hidden. For a shared
  // frame, return the worker's completed handoff without copying to output.
  bool finishPendingFrame(PlayerOutput &renderer, double now, std::string &error) {
    if (compositionSurface) {
      HRESULT ignored = S_OK;
      return plugin->renderComposition(now, plugin.delay,
          NativePluginSession::CompositionFrame::Discard, ignored, error);
    }
    if (auto *output = renderer.dx12()) {
      return plugin->render12(now, plugin.delay, [output](auto *surface, auto *fence, UINT64 value, std::string &failure) {
        return output->pollFrame(surface, fence, value, failure, true);
      }, error, nullptr, true);
    }
    return plugin->render(nullptr, now, plugin.delay, error, NativePluginSession::SharedFrame11::Discard);
  }

  bool draw(PlayerOutput &renderer, double now, std::string &error, bool interactive = false) {
    if (auto *output=renderer.dx12()) {
      if (!plugin) return false;
      if (compositionSurface) {
        HRESULT presented = S_OK;
        const auto frame = output->validating ? NativePluginSession::CompositionFrame::Validate
                                              : NativePluginSession::CompositionFrame::Interactive;
        if (!plugin->renderComposition(now, plugin.delay, frame, presented, error))
          return false;
        return output->validating || plugin.framePending() ||
               output->queueComposition(plugin->compositionOutput(), error);
      }
      const bool polling = interactive && !output->validating;
      return plugin->render12(now,plugin.delay,[output, polling](auto *surface,auto *fence,UINT64 value,std::string &failure) {
        if (polling)
          return output->pollFrame(surface, fence, value, failure);
        return output->copyFrame(surface, fence, value, failure) ? FrameHandoff::Completed : FrameHandoff::Failed;
      },error,nullptr,polling);
    }
    if (plugin)
      return plugin->render(renderer.outputTexture(), now, plugin.delay, error,
          interactive ? NativePluginSession::SharedFrame11::Interactive : NativePluginSession::SharedFrame11::Synchronous);
    // No selected worker: preserve the plain D3D11 output used for
    // calibration, startup and recovery. Data renderers live in DataWorker.
    renderer.beginFrame(false);
    return true;
  }
};

// An explicit settings ticket owns the current scene until its candidate is
// committed, rolled back, or that scene is retired. Terminal receipts never
// re-run the operation. The plugin ABI and the legacy pipe reply are unchanged.
struct PendingPackSettings {
  std::string ticket, fingerprint;
  PackSettingsCandidate candidate, previous;
  std::optional<PackSettingsCandidate> stored;
  PackSettingsStore::ProfileSnapshot storedSnapshot;
  PackAppearance appearance;
  std::optional<bool> persist;
  json readyBundle;
  uint64_t sceneGeneration = 0;
  bool rollingBack = false, cancelled = false, persisted = false;
  bool overtakenByPause = false;
  std::string failure;
};
struct PackSettingsReceipt {
  std::string ticket, fingerprint;
  json result;
};
struct PreparedWallpaper {
  bool deferProfileWrite = false;
  std::unique_ptr<Dx12Output> output;
  Microsoft::WRL::ComPtr<ID3D12Device> cancelledDevice;
  Microsoft::WRL::ComPtr<ID3D11Device> device11;
  unsigned width = 0, height = 0;
  Scene scene;
  PackSettingsCandidate profile;
  std::string details;
  std::string error;
};

enum class SelectionPurpose { User, Direct, Startup, Recovery, Reconnect };

struct WallpaperSelection {
  uint64_t attempt;
  std::string id;
  fs::path directory, module;
  std::string revision;
  ExecutableLaunchPolicy executionPolicy;
  std::optional<Pack> retained;
  unsigned width, height;
  ULONGLONG started;
  bool onlyIfEmpty;
  SelectionPurpose purpose;
  std::shared_ptr<void> cancel, completed;
  std::future<PreparedWallpaper> work;
  std::optional<KeyEvent> firstDown;
  bool firstReleased = false;
  std::optional<std::promise<json>> testKeyReply;
  std::optional<std::promise<json>> directSelection;
};

// A candidate can pass its detached draw and fail at the window. Preserve
// the exact live profile and revision until the host accepts a real frame.
struct PreviousWallpaper {
  std::optional<Pack> pack;
  std::optional<PackSettingsCandidate> profile;
  PackAppearance appearance;
  std::optional<ImportedRevision> pendingRevision;
  std::string fallback;
  bool revisionSaved = true, profileSaved = true;
  json lastConfirmed;
  Scene scene; // Retained only when both surfaces use the same compositor.
};

struct FirstSubmission {
  WallpaperSelection request;
  PreviousWallpaper previous;
  std::string details;
  PackSettingsStore::ProfileSnapshot profileSnapshot;
};

// One metadata query per poll. Track replacement as well as writes in place.
struct MediaFileStamp {
  WIN32_FILE_ATTRIBUTE_DATA data{};
  DWORD error = ERROR_SUCCESS;
  explicit MediaFileStamp(const fs::path &path) {
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
      error = GetLastError();
  }
  bool missing() const { return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND; }
  bool regular() const { return !error && !(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY); }
  bool operator==(const MediaFileStamp &other) const {
    if (error || other.error) return error == other.error;
    return regular() == other.regular() && data.nFileSizeHigh == other.data.nFileSizeHigh &&
           data.nFileSizeLow == other.data.nFileSizeLow &&
           CompareFileTime(&data.ftCreationTime, &other.data.ftCreationTime) == 0 &&
           CompareFileTime(&data.ftLastWriteTime, &other.data.ftLastWriteTime) == 0;
  }
};

struct MediaConfig {
  std::optional<MediaFileStamp> stamp;
  std::string id, error;
  FramePacer::Time retryRead{};
  std::uint64_t reads = 0;

  bool refresh(const fs::path &file) {
    const MediaFileStamp current(file);
    if (stamp == current && (retryRead == FramePacer::Time{} || FramePacer::Clock::now() < retryRead))
      return false;
    stamp = current;
    retryRead = {};
    id.clear();
    error.clear();
    if (current.missing()) return true;
    if (!current.regular()) {
      error = "Cannot access background media configuration";
      return true;
    }
    if (current.data.nFileSizeHigh || current.data.nFileSizeLow > 1024 * 1024) {
      error = "Background media configuration exceeds size limit";
      return true;
    }
    try {
      ++reads;
      id = readJson(file).value("*", std::string{});
    } catch (const json::exception &) {
      error = "Invalid background media configuration";
    } catch (const std::exception &) {
      error = "Cannot read background media configuration";
      // A concurrent writer may temporarily deny read access without changing the stamp.
      retryRead = FramePacer::Clock::now() + std::chrono::seconds(10);
    }
    return true;
  }
};

class Player {
public:
  explicit Player(Options options)
      : options_(std::move(options)),
        mapping_(options_.importTrial ? PlayerConfig{} : PlayerConfig::load(options_.root)),
        settings_(options_.stateDir) {
    if (options_.previewStream) {
      preview_.emplace(GetStdHandle(STD_OUTPUT_HANDLE));
      idleWidth_ = PreviewStream::Width;
      idleHeight_ = PreviewStream::Height;
    }
  }
  int run();
  json trialWallpaper();
  json dispatch(const json &request, std::future<json> *directSelection = nullptr);
  LRESULT message(HWND window, UINT message, WPARAM w, LPARAM l);

private:
  json status() const;
  json listMonitors(const std::vector<Monitor> &displays) const;
  json listDevices(bool refresh = false);
  json listPacks(const json &request);
  json catalogEntry(const Pack &pack) const;
  json listPalettes() const;
  const std::vector<EffectRgb> &activePalette() const;
  void openManager(const wchar_t *argument = nullptr);
  void quitSession(HWND window, const char *source);
  void claimExitShortcut(HWND window);
  void registerTrayIcon();
  void saveSettings();
  void chooseMonitor(bool persistBinding = false) {
    chooseMonitor(persistBinding, testMonitors_ ? *testMonitors_ : monitors());
  }
  void chooseMonitor(bool persistBinding, const std::vector<Monitor> &displays);
  bool offscreenOnly() const { return options_.headless && !testMonitors_; }
  bool usesOutputWindow() const { return !options_.headless || options_.testWindow != TestWindow::None; }
  bool gpuDeviceLost() const {
    return renderer_.deviceLost() || (scene_.plugin && scene_.plugin->compositionDeviceLost());
  }
  bool outputReady() const {
    return !presenter_.unknown() && !sessionLocked_ && hasMonitor_ && !graphicsSuspended_ && !outputRetryAt_ &&
           renderer_.hasRenderTarget() && (activeNativeModule_.empty() || scene_.plugin);
  }
  // This output never stands for a successful wallpaper playback receipt.
  bool basicTargetEligible() const;
  bool basicFallbackReady() const { return basicTargetEligible() && basicFeedback_.ready(); }
  void refreshBasicFeedback();
  bool observeSessionLock();
  void withdrawDisplay();
  void invalidateMonitor(const char *reason);
  void setSessionLocked(bool locked);
  int handleKey(const KeyEvent &event);
  void clearInputState();
  void pumpGameInput();
  bool resizeOutput(unsigned width, unsigned height, std::string &error);
  bool selectPack(const std::string &id, std::string &error);
  bool canPrepareSelection(const Pack &pack) const;
  bool resumeCandidate(const Pack &pack, SelectionPurpose purpose, std::string &error, bool retained = false);
  json beginSelection(const std::string &id, bool onlyIfEmpty, const std::string &ticket = {},
                      SelectionPurpose purpose = SelectionPurpose::User, const Pack *retained = nullptr,
                      bool replacePending = false);
  json selectionReply(json result) const;
  json findSelection(const std::string &ticket) const;
  void rememberSelection(const json &result);
  void startSavedWallpaper();
  void startReconnect();
  void finishSelection();
  void acceptSelection(const WallpaperSelection &request);
  bool authorize(const Pack &pack, std::string &error, const ExecutableLaunchPolicy *prepared = nullptr);
  bool submissionCurrent(std::string &error);
  void settleDeferredSelection();
  void reportSelection(WallpaperSelection &request, const std::string &details, bool retryPreview = false);
  void settleFirstSubmission(const char *state, std::string error = {}, bool restore = true);
  void restorePrevious(PreviousWallpaper &previous);
  void useProfile(const Pack &pack, const PackSettingsCandidate &profile, const PackAppearance &appearance);
  void cancelSelection(const char *reason);
  void interruptSelection(const char *reason);
  bool activatePrepared(const Pack &pack, PreparedWallpaper &prepared, std::string &error,
                        bool reconnect = false);
  void saveSelection();
  bool selectCandidate(const Pack &pack, std::string &error, PreparedWallpaper *prepared = nullptr);
  void confirmImportedPlayback();
  bool restoreSelection(const std::string &id, std::string &error, bool previousOnly = false);
  json protectedImportRevisions(const std::string &id) const;
  bool activatePack(const Pack *found, std::string &error, bool restoringDevice = false);
  bool activateOnCurrentOutput(const Pack *found, std::string &error, bool restoringDevice,
                               PreparedWallpaper *prepared = nullptr, bool *allowOutputRetry = nullptr);
  bool initializeOutput(bool use12, unsigned width, unsigned height, bool temporary,
                        std::string &error, bool allowComposition = true);
  const Pack *selectedPack() const;
  bool importUpdatePending(const Pack &pack) const;
  bool setDesktopMode(bool transparent,std::string &error);
  void refreshDesktopLayer(const char *trigger = "shell-event");
  HWND desktopShell() const;
  bool shouldShowDesktop() const { return visible_ && outputReady() && !packId_.empty(); }
  void showDesktopLayer();
  std::string desktopContext() const;
  void updateVisibility();
  void refreshDisplayGuard();
  void refreshKeyboardTaskbar();
  void stopEffects();
  void applyAppearance();
  std::vector<Pack> refreshPacks();
  bool canKeepWorker(const Pack &pack) const;
  void publishCatalog(WallpaperCatalogSnapshot &snapshot);
  void startCatalogScan();
  const Pack &requirePack(const std::string &id) const;
  void applyProfile(const PackSettingsCandidate &profile, const PackAppearance &appearance);
  void updateProfile(PackSettingsCandidate &profile, const PackAppearance &appearance,
                     std::optional<bool> persist, SceneWorker::SettingsSource source, const char **stage = nullptr,
                     bool pluginAlreadyApplied = false, bool *persisted = nullptr);
  static std::string requireSettingsTicket(const json &request);
  json findSettingsReceipt(const std::string &ticket, const std::string *fingerprint = nullptr) const;
  json rememberSettingsReceipt(std::string ticket, std::string fingerprint, json result);
  json beginSettingsTicket(const std::string &ticket, const std::string &fingerprint,
                           PackSettingsCandidate candidate, const PackAppearance &appearance,
                           std::optional<bool> persist, json readyBundle);
  bool issueSettingsCallback(const json &values);
  bool completeSettingsCallback();
  void cancelSettingsTicket(const std::string &reason);
  void retireSettingsTicket(const std::string &reason);
  void finishSettingsTicket(const char *state, std::string error = {}, bool releaseHold = true);
  void settingsPreviewReady(const std::string &id);
  bool sendPluginEvent(uint32_t type, float x = 0, float y = 0, const char *code = "",
                       bool *inputResetQueued = nullptr);
  bool deliverPluginEvent(uint32_t type, float x, float y, const char *code, const char *values = "{}",
                          bool interactive = false);
  bool completePluginEvent(uint32_t type);
  bool pluginPointerEnabled() const;
  bool hitPlugin(float x, float y);
  void resetPluginPointer(bool cancel = true);
  void pluginFailed();
  void fallBackAfterWallpaperFailure();
  void retryMissingWallpaper(FramePacer::Time now);
  std::array<float, 2> pointerPosition(POINT client) const;
  void validateLiveUniforms(const PackAppearance &appearance) const;
  int trigger(float x, float y, const std::string &code = {});
  void releaseGraphics();
  void suspendGraphics();
  void scheduleDeviceRecovery(const std::string &error);
  void recoverGraphics();
  bool restoreDevice(std::string &error);
  void render();
  HRESULT submitWindow(IDXGISwapChain *chain, WindowPresenter::Diagnostic diagnostic = {});
  LRESULT duringPresentation(HWND, UINT, WPARAM, LPARAM);
  void drainPresentation();
  bool hasMotion() const;
  unsigned renderFps() const { return preview_ ? PreviewStream::Fps : 60; }
  static LRESULT CALLBACK procedure(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto *self = reinterpret_cast<Player *>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (m == WM_NCCREATE) {
      self = static_cast<Player *>(reinterpret_cast<CREATESTRUCTW *>(l)->lpCreateParams);
      SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    return self ? self->message(h, m, w, l) : DefWindowProcW(h, m, w, l);
  }
  Diagnostics diagnostics_;
  // Members are destroyed in reverse order. Keep the display names reserved
  // until the window, guard, scenes and output resources have all retired.
  DisplayClaims displayClaims_;
  Options options_;
  PlayerConfig mapping_;
  PackSettingsStore settings_;
  std::optional<PackSettingsCandidate> activeProfile_;
  // A catalog refresh may replace the item even while its worker is live.
  std::optional<Pack> activePack_;
  bool activeImport() const { return activePack_ && !activePack_->importedRevision.empty(); }
  std::optional<ImportedRevision> pendingImportedPlayback_;
  bool settingsSaved_ = true, profileSaved_ = true, revisionSaved_ = true;
  const char *presentation() const {
    if (presenter_.unknown())
      return "unknown";
    if (packId_.empty())
      return "empty";
    if (!visible_ || sessionLocked_)
      return "hidden";
    if (!offscreenOnly() && (!outputReady() || deviceRetryAt_))
      return "unbound";
    if (options_.headless || !usesOutputWindow())
      return "offscreen";
    return scene_.hasSubmission ? "submitted" : "prepared";
  }
  PackAppearance activeAppearance_;
  json legacyAppearance_ = json::object();
  std::string legacyPackId_;
  HWND window_ = nullptr;
  GpuPreference gpuPreference_ = GpuPreference::Discrete;
  PlayerOutput renderer_;
  WindowPresenter presenter_;
  bool pauseAfterPresent_ = false, hideAfterPresent_ = false, stopAfterPresent_ = false, lockDuringPresent_ = false;
  std::map<UINT, WPARAM> afterPresent_;
  std::string lastConfirmedPack_;
  ULONGLONG lastConfirmedAt_ = 0;
  BasicKeyFeedback basicFeedback_;
  // The layer owns the compositing target only. A second ordinary data worker
  // owns all linked media decoding and rendering, never the input Player.
  std::unique_ptr<PlayerOutput> mediaLayer_;
  std::unique_ptr<NativePluginSession> mediaScene_;
  bool mediaReady_=false, mediaPaused_=false;
  StaticMediaPresentation staticMedia_;
  std::uint64_t mediaFrames_=0;
  MediaConfig mediaConfig_;
  std::optional<MediaFileStamp> mediaStamp_;
  unsigned mediaWidth_ = 0, mediaHeight_ = 0;
  std::uint64_t mediaLoadAttempts_ = 0;
  FramePacer::Time mediaRetryAt_{};
  fs::path mediaPath_;
  std::string mediaId_, mediaError_;
  HWND mediaTarget_ = nullptr;
  bool mediaVideo_ = false;
  void syncMedia();
  void releaseMediaLayer();
  void failMedia(std::string issue);
  void clearMedia();
  void drawMedia();
  std::optional<PreviewStream> preview_;
  PreviewMirror mirror_;
  LiveFrames liveFrames_;
  bool canMirrorFrames() const {
    return !options_.headless && !desktopActive_ && !paused_ && visible_ && !sessionLocked_ &&
           outputReady() && (!renderer_.dx12() || scene_.plugin);
  }
  void resetKeyboardCapture() {
    if (keyboard_) keyboard_->resetInput(false);
    gameInput_.resetCapture();
  }
  void physicalKey(InputRoute::Source source, const KeyEvent &event) {
    const bool shared = source == InputRoute::Source::Game && !event.down && keyboard_ &&
                        keyboard_->sharedHold(event.usage);
    if (!gameInput_.accept(source, event.usage, event.down, event.messageTime, shared))
      return;
    mirror_.key(event, packId_);
    handleKey(event);
  }
  unsigned idleWidth_=1920,idleHeight_=720;
  Scene scene_;
  uint64_t sceneGeneration_ = 0;
  std::optional<PendingPackSettings> pendingSettings_;
  std::deque<PackSettingsReceipt> settingsReceipts_;
  ExpiredRequests expiredSettingsTickets_;
  std::string pluginFallback_;
  std::string preservedPackId_;
  fs::path activeNativeModule_;
  std::string activeDesktopControl_, desktopError_;
  DesktopWallpaperLayer desktopLayer_;
  // Requested transparency survives a temporary inability to display a safe layer.
  bool desktopActive_=false;
  DesktopRecovery desktopRecovery_;
  void deferDesktop(DesktopRecovery::Issue issue = DesktopRecovery::Issue::AccessBlocked);
  bool activeNativeUsesD3D12_ = false;
  struct MissingWallpaper {
    fs::path module;
    FramePacer::Time retryAt;
    std::chrono::seconds delay{1};
  };
  std::optional<MissingWallpaper> missingWallpaper_;
  bool pluginRecoveryPending_ = false;
  bool reconnectPending_ = false;
  FramePacer::Time renderRestartAfter_{};
  unsigned deviceRetrySeconds_ = 1;
  std::string deviceRecoveryError_;
  bool pluginPointerDown_ = false;
  std::unique_ptr<RawKeyboard> keyboard_;
  InputRelay gameInput_;
  GameInputPreference gamePreference_;
  bool gamePreferenceSaveFailed_ = false;
  std::uint64_t gameInputDownEvents_ = 0, gameInputUpEvents_ = 0;
  CommandMailbox commands_;
  CommandCall *dispatching_ = nullptr; // Window thread only, scoped to dispatch().
  IpcServer server_;
  DisplayGuard displayGuard_;
  KeyboardTaskbar keyboardTaskbar_;
  NOTIFYICONDATAW tray_{};
  TrayMenu *activeTrayMenu_ = nullptr;
  bool exitShortcut_ = false, quittingSession_ = false;
  bool sessionLocked_ = false, sessionNotifications_ = false;
  bool resumeTopologyPending_ = false;
  UINT taskbarCreated_ = 0;
  HICON icon_ = nullptr;
  RECT outputBounds_{};
  uint64_t monitorGeneration_ = 1;
  bool hasMonitor_ = false, paused_ = false, visible_ = true;
  FrameCommit frame_;
  bool persistedPaused_ = false;
  bool exclusiveDisplay_ = false;
  bool hideKeyboardTaskbar_ = false;
  bool keyboardTaskbarFailed_ = false;
  bool keyboardZOrderTimer_ = false;
  HANDLE temporaryPauseOwner_ = nullptr;
  DWORD temporaryPauseOwnerPid_ = 0;
  int fps_ = 60;
  bool runtimeControls_ = false;
  bool wakeOnKey_ = false;
  uint64_t framesRendered_ = 0;
  LARGE_INTEGER diagnosticTriggerTicks_{}, diagnosticFrameTicks_{};
  uint64_t diagnosticFrameNumber_ = 0;
  Dx12PresentCounters dx12PresentCounters_;
  FramePacer pacer_;
  FrameLatencyGuard swapWait_;
  std::optional<FramePacer::Time> deviceRetryAt_, monitorSuspendAt_, outputRetryAt_;
  bool graphicsSuspended_ = false, ignoreSwapWait_ = false;
  std::unique_ptr<PerfStats> perf_;
  void initializePerfStats() {
    if (!options_.perfStats || !options_.headless)
      return;
    perf_ = std::make_unique<PerfStats>();
    if (renderer_.dx12())
      perf_->initializeHost(utf8(renderer_.adapterName()));
    else if (!perf_->initialize(renderer_.device()))
      perf_.reset();
  }
  bool highResolutionWait_ = false;
  float effectScale_ = 1, frameMs_ = 0;
  float effectBrightness_ = 1;
  float effectSpeed_ = 1, spriteDuration_ = 0;
  float effectIntensity_ = 1;
  std::array<std::uint8_t, 3> effectColor_{255, 255, 255};
  float effectSaturation_ = 1, effectHue_ = 0;
  std::string effectPalette_ = "original";
  std::vector<EffectRgb> effectPaletteColors_ = defaultCustomPalette();
  std::string packId_, monitorDevice_, error_;
  std::optional<std::vector<Monitor>> testMonitors_;
  bool testResizeFailure_ = false;
  bool testInvalidDesktopSibling_ = false;
  bool testDesktopAccessDenied_ = false, testDesktopAnchorsDenied_ = false;
  unsigned testDesktopBindFailures_ = 0;
  std::string lastDesktopDiagnostic_;
  bool testAttachFailure_ = false;
  std::string testPresentPack_;
  HRESULT testPresentResult_ = S_OK;
  WindowPresenter::Diagnostic testPresentDelay_;
  std::string storedMonitorDevice_, monitorError_;
  DisplayIdentity monitorIdentity_;
  // The persisted binding is a preference; retain the observed physical
  // output separately so an equivalent GDI name/rectangle cannot mask a new target.
  DisplayIdentity outputIdentity_;
  std::vector<Pack> packs_;
  std::uint64_t catalogRevision_ = 0;
  CatalogScan catalogScan_;
  std::optional<WallpaperSelection> selection_;
  std::optional<FirstSubmission> firstSubmission_;
  // Only bridges finishSelection to the immediately following startup
  // attempt. The runtime still resolves the requested adapter normally.
  Microsoft::WRL::ComPtr<ID3D12Device> startupDevice_;
  std::shared_ptr<void> retiringSelection_;
  SelectionCommit selections_;
  json selectionResult_ = nullptr;
  json pendingExecutionPolicy_ = nullptr;
  std::deque<json> selectionHistory_;
  ExpiredRequests expiredSelections_;
  std::string startupWallpaper_;
  std::chrono::steady_clock::time_point lastInput_ = std::chrono::steady_clock::now();
};
json Player::status() const {
  const char *surfaceProblem = desktopActive_ ? desktopLayer_.surfaceProblem(outputBounds_) : nullptr;
  const bool desktopReady = !desktopActive_ || !shouldShowDesktop() ||
                            (!desktopRecovery_.waiting() && !desktopRecovery_.confirming() &&
                             !surfaceProblem && desktopError_.empty());
  const auto input = keyboard_ ? keyboard_->diagnostics() : RawKeyboard::Diagnostics{};
  const bool gameInputAvailable = InputRelay::helperAvailable();
  const auto guardError = options_.headless ? std::string() : displayGuard_.error();
  PROCESS_MEMORY_COUNTERS memory{};
  memory.cb = sizeof(memory);
  GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory));
  FILETIME created{}, exited{}, kernel{}, user{};
  GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
  ULARGE_INTEGER k{}, u{};
  k.LowPart = kernel.dwLowDateTime;
  k.HighPart = kernel.dwHighDateTime;
  u.LowPart = user.dwLowDateTime;
  u.HighPart = user.dwHighDateTime;
  // A disconnected display can be absent indefinitely. Report deferred work
  // separately so a background handoff does not wait for a physical reconnect.
  const bool deferred = !hasMonitor_ && !offscreenOnly() && !startupWallpaper_.empty();
  // The UI thread owns the scene for this entire reply. Query the worker's
  // data metrics once rather than mixing repeated reads during its updates.
  const auto data = scene_.plugin ? scene_.plugin->dataMetrics() : std::nullopt;
  const auto metrics = data.value_or(NativePluginSession::DataMetrics{});
  const char *executionMode = data ? "data-ordinary" : scene_.plugin ? scene_.plugin->executionMode() : "none";
  const bool dataRenderer = std::string_view(executionMode) == "data-ordinary";
  const auto workerPid = scene_.plugin ? scene_.plugin->workerPid() : 0;
  json result = {
      {"running", true},
      {"exitShortcutRegistered", exitShortcut_},
      {"playerPid", GetCurrentProcessId()},
      {"asyncWallpaperSelection", true},
      {"wallpaperSelectionReplay", true},
      {"deferredWallpaperId", deferred ? startupWallpaper_ : std::string{}},
      {"restoringWallpaper", firstSubmission_.has_value() || (!startupWallpaper_.empty() && !deferred) || pluginRecoveryPending_ ||
           (reconnectPending_ && !sessionLocked_ && (hasMonitor_ || offscreenOnly())) ||
           (selection_ && selection_->purpose != SelectionPurpose::User &&
           selection_->purpose != SelectionPurpose::Direct &&
           selectionResult_["state"] == "loading")},
      {"nativeWorkerPid", workerPid}, {"dataRendererPid", dataRenderer ? workerPid : 0},
      {"dataExecutionMode", dataRenderer ? "ordinary" : "none"},
      {"nativeExecutionMode", executionMode},
        {"nativeBuiltinDeviceReused", scene_.plugin && scene_.plugin->builtinDeviceReused()},
      {"nativeRenderPending", scene_.plugin.framePending()},
      {"nativeEventPending", scene_.plugin.eventPending()},
      {"nativeHitTestPending", scene_.plugin.hitTestPending()},
      {"asyncPackSettings", true},
      {"executionPolicyVersion", 1},
      {"pendingExecutionPolicy", pendingExecutionPolicy_},
      {"packSettingsPending", pendingSettings_.has_value()},
      {"nativeDeferredInputs", scene_.plugin.queued()},
      {"nativeWorkerAbi", scene_.plugin ? scene_.plugin->renderAbi() : 0},
      {"basicFallbackReady", basicFallbackReady()},
      {"basicFallbackFrames", basicFeedback_.frames()},
      {"basicFallbackWidth", basicFallbackReady() ? idleWidth_ : 0u},
      {"basicFallbackHeight", basicFallbackReady() ? idleHeight_ : 0u},
      {"hostD3D11Device", renderer_.device() != nullptr},
      {"hostD3D12Device", renderer_.dx12() && (renderer_.dx12()->device() ||
            (scene_.plugin && scene_.plugin->compositionOutput()))},
      {"dx12Presentation", !renderer_.dx12() ? "none" : renderer_.dx12()->composes() ?
                               "host-composition" : "shared-copy"},
      {"runtimeRoot", utf8(options_.root.wstring())},
      {"inputElevated", processElevated()},
      {"gameInputActive", gameInput_.active()},
      {"gameInputEnabled", gamePreference_.enabled},
      {"gameInputSaveFailed", gamePreferenceSaveFailed_},
      {"gameInputPending", gameInput_.pending()},
      {"gameInputError", gameInput_.error()},
      {"gameInputDownEvents", gameInputDownEvents_},
      {"gameInputUpEvents", gameInputUpEvents_},
      {"gameInputSupported", !processElevated() && mapping_.deviceGroup == input_relay::DeviceGroup},
      {"gameInputAvailable", gameInputAvailable},
      {"gameInputInstalled", gameInputAvailable},
      {"playerStateDirectory", utf8(options_.stateDir.wstring())},
      {"playerExplicitPipe", options_.explicitPipe ? utf8(options_.pipe) : ""},
      {"headlessHardware", options_.hardwareHeadless},
      {"presentPending", presenter_.unknown() || renderer_.presentPending()},
      {"gpuRecovering", deviceRetryAt_.has_value() || outputRetryAt_.has_value()},
      {"graphicsSuspended", graphicsSuspended_},
      {"mediaBackgroundId", mediaId_},
      {"mediaBackgroundReady", mediaLayer_ && mediaScene_ && mediaReady_},
      {"mediaBackgroundWorkerPid", mediaScene_ ? mediaScene_->workerPid() : 0},
      {"mediaBackgroundExecutionMode", mediaScene_ ? mediaScene_->executionMode() : "none"},
      {"mediaBackgroundFrames", mediaFrames_},
      {"mediaBackgroundError", mediaError_},
      {"desktopLayerFallback", desktopActive_ && desktopLayer_.fallback()},
      {"desktopLayerActive", desktopActive_ && desktopLayer_.ownSurface() && desktopReady},
      {"desktopLayerVisible", desktopActive_ && !desktopRecovery_.waiting() && !surfaceProblem},
      {"desktopLayerMode", desktopRecovery_.waiting() ? "pending" : desktopLayer_.mode()},
      {"desktopLayerPending", desktopRecovery_.waiting()},
      {"desktopLayerConfirming", desktopRecovery_.confirming()},
      {"desktopLayerIssue", desktopRecovery_.waiting() ? desktopRecovery_.issue() :
                            (!desktopReady && surfaceProblem ? surfaceProblem : "")},
      {"presentsCompleted", renderer_.presentsCompleted()},
      {"presentsBusy", renderer_.presentsBusy()},
      {"lastPresentResult", renderer_.lastPresentResult()},
      {"previewFrames", canMirrorFrames()},
      {"previewEpoch", liveFrames_.epoch()},
      {"previewKeyMirror", !options_.headless && keyboard_ && keyboard_->registered()},
      {"previewFollowing", options_.previewFollow},
      {"previewDownEvents", mirror_.downs},
      {"previewUpEvents", mirror_.ups},
      {"rawInputRegistered", keyboard_ && keyboard_->registered()},
      {"shortcutHookActive", keyboard_ && keyboard_->shortcutHookActive()},
      {"shortcutDownEvents", input.shortcutDownEvents},
      {"recoveredAltReleases", input.recoveredAltReleases},
      {"selectedKeyboardDevices", keyboard_ ? keyboard_->selectedDeviceCount() : 0},
      {"rawInputPackets", input.packets},
      {"selectedKeyboardPackets", input.selectedPackets},
      {"keyDownEvents", input.downEvents},
      {"keyUpEvents", input.upEvents},
      {"rawInputReadErrors", input.readErrors},
      {"lastRawInputAgeMs",
       input.lastPacketMs ? json(GetTickCount64() - input.lastPacketMs) : json(nullptr)},
      {"paused", paused_},
      {"calibrationPauseOwnerPid", temporaryPauseOwner_ ? json(temporaryPauseOwnerPid_) : json(nullptr)},
      {"visible", visible_},
      {"fps", fps_},
      {"renderFpsLimit", renderFps()},
      {"effectBrightness", effectBrightness_},
      {"backgroundBrightness", activeAppearance_.backgroundBrightness},
      {"backgroundSaturation", activeAppearance_.backgroundSaturation},
      {"backgroundHue", activeAppearance_.backgroundHue},
      {"backgroundColor", activeAppearance_.backgroundColor},
      {"effectScale", effectScale_},
      {"effectIntensity", effectIntensity_},
      {"effectColor", effectColor_},
      {"effectSaturation", effectSaturation_},
      {"effectSpeed", effectSpeed_},
      {"spriteDuration", spriteDuration_},
      {"effectHue", normalizedEffectHue(activePalette(), effectHue_)},
      {"effectPalette", effectPalette_},
      {"effectPaletteColors", effectPaletteColors_},
      {"effectivePaletteColors", activePalette()},
      {"effectVariantCount", dataRenderer ? scene_.dataVariantCount : std::size_t{0}},
      {"appearanceSupport", (!scene_.empty() || runtimeControls_) ? "full" : "tint_scale"},
      {"packId", packId_},
      {"packSettingsRevision", activeProfile_ ? activeProfile_->revision : 0},
      {"importedRevision", activePack_ ? activePack_->importedRevision : ""},
      {"deviceGroup", mapping_.deviceGroup},
      {"calibrationRevision", mapping_.revision},
      {"calibrationError", mapping_.calibrationError.empty() ? json(nullptr)
                                                             : json(mapping_.calibrationError)},
      {"calibratedKeys", mapping_.keys().size()},
      {"monitorDevice", monitorDevice_},
      {"monitorConnected", hasMonitor_},
      {"monitorGeneration", monitorGeneration_},
      {"outputReady", outputReady() && desktopReady},
      {"monitorError", monitorError_.empty() ? json(nullptr) : json(monitorError_)},
      {"exclusiveDisplay", exclusiveDisplay_},
      {"hideKeyboardTaskbar", hideKeyboardTaskbar_},
      {"keyboardTaskbarFailed", keyboardTaskbarFailed_},
      {"gpuPreference", gpuPreference_ == GpuPreference::Integrated ? "integrated" : "discrete"},
      {"gpuAdapter", utf8(renderer_.adapterName())},
      {"gpuAdapterLuid", renderer_.adapterLuid()},
      {"outputWidth", renderer_.width()},
      {"outputHeight", renderer_.height()},
      {"displayGuardActive", !options_.headless && displayGuard_.active()},
      {"displayGuardMode", options_.headless ? std::string("headless") : displayGuard_.mode()},
      {"displayGuardError", guardError.empty() ? json(nullptr) : json(guardError)},
      {"activeEffects", dataRenderer ? std::size_t(metrics.effects) : std::size_t{0}},
      {"activeParticles", dataRenderer ? metrics.particles : 0u},
      {"renderer", !renderer_.hasRenderTarget() ? (basicFallbackReady() ? "GDI/BasicFeedback" : "none")
                   : renderer_.dx12() ? (scene_.plugin ? "D3D12/NativePlugin" : "D3D12")
                   : scene_.plugin ? (dataRenderer
                                       ? "D3D11/BuiltInData" : "D3D11/NativePlugin")
                   : "D3D11"},
      {"frameMs", frameMs_},
      {"framesRendered", framesRendered_},
      {"redrawPending", frame_.needed()},
      {"presentation", presentation()},
      // Null means the current choice has not reached that persistence
      // boundary. False is reserved for a completed save that failed.
      {"settingsSaved", firstSubmission_ ? json(nullptr) : json(settingsSaved_ && profileSaved_)},
      {"revisionSaved", pendingImportedPlayback_ ? json(nullptr) : json(revisionSaved_)},
      {"effectsEvicted", dataRenderer ? metrics.evicted : uint64_t{0}},
      {"highResolutionWait", highResolutionWait_},
      {"backgroundCopy", dataRenderer ? metrics.backgroundCopy : renderer_.usingBackdropCopy()},
      {"spriteAtlas", dataRenderer ? (metrics.atlas==3 ? "3d" : metrics.atlas==2 ? "2d" : "none") : "none"},
      {"cpuTimeMs", (k.QuadPart + u.QuadPart) / 10000.0},
      {"memoryMB", memory.WorkingSetSize / (1024.0 * 1024.0)},
      {"error", !error_.empty() ? json(error_) :
                (desktopRecovery_.waiting() && shouldShowDesktop()
                    ? json("透明显示暂时受阻，正在自动重试。可将背景不透明度调回 100%。") : json(nullptr))},
      {"headless", options_.headless},
      {"nativePaintballReady", false}};
  if (options_.headless) {
    result["mediaBackgroundConfigReads"] = mediaConfig_.reads;
    result["mediaBackgroundLoadAttempts"] = mediaLoadAttempts_;
    result["mediaBackgroundPresentAttempts"] = mediaLayer_
        ? mediaLayer_->presentsCompleted() + mediaLayer_->presentsBusy() : 0;
    result["catalogScanReady"] = catalogScan_.valid() &&
        catalogScan_.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
  }
  if (presenter_.unknown()) {
    result["presentAttempt"] = presenter_.serial();
    result["lastConfirmedPackId"] = lastConfirmedPack_;
    result["lastConfirmedAgeMs"] = lastConfirmedAt_ ? json(GetTickCount64() - lastConfirmedAt_) : json(nullptr);
    result["settling"] = true;
  }
  if (options_.dx12PresentStats) {
    const auto &counters = dx12PresentCounters_;
    result["dx12PresentStats"] = {{"drawCalls", counters.drawCalls},
                                  {"presentResults", counters.presentResults},
                                  {"submitted", counters.submitted},
                                  {"busy", counters.busy},
                                  {"occluded", counters.occluded},
                                  {"otherResults", counters.otherResults},
                                  {"retries", counters.retries},
                                  {"retriesWithDraw", counters.retriesWithDraw},
                                  {"idleRetriesWithDraw", counters.idleRetriesWithDraw}};
  }
  return result;
}
json Player::listMonitors(const std::vector<Monitor> &displays) const {
  json list = json::array();
  const auto *selected = resolveMonitor(displays, monitorIdentity_);
  for (const auto &m : displays) {
    int width = m.bounds.right - m.bounds.left, height = m.bounds.bottom - m.bounds.top;
    std::string id = utf8(m.device);
    list.push_back({{"device", id},
                    {"monitorIdentity", utf8(m.identity.path)},
                    {"monitorSerial", utf8(m.identity.serial)},
                    {"label", std::string(m.primary ? "主屏"
                                                    : (width == 1920 && height == 720 ? "键盘副屏候选"
                                                                                      : "显示器")) +
                                  " · " + std::to_string(width) + " × " + std::to_string(height)},
                    {"width", width},
                    {"height", height},
                    {"x", m.bounds.left},
                    {"y", m.bounds.top},
                    {"primary", m.primary},
                    {"selected", &m == selected && id == monitorDevice_}});
  }
  return list;
}
json Player::listDevices(bool refresh) {
  const auto devices = refresh && keyboard_ ? keyboard_->refreshDevices()
                                             : RawKeyboard::enumerate(mapping_.deviceGroup);
  if (!devices)
    throw std::runtime_error("无法读取键盘设备，请重试刷新。");
  json list = json::array();
  for (const auto &d : *devices) {
    if (d.path.empty())
      continue;
    std::string path = utf8(d.path);
    std::string folded = path;
    std::transform(folded.begin(), folded.end(), folded.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    size_t vid = folded.find("VID_");
    std::string group = vid == std::string::npos ? path : folded.substr(vid, 17);
    auto existing = std::find_if(list.begin(), list.end(),
                                 [&](const json &item) { return item.at("id") == group; });
    if (existing == list.end()) {
      const bool action75 = group == "VID_1CA6&PID_1A0B";
      const auto label = action75 ? std::string("Action75")
                                  : std::string("其他键盘 ") + std::to_string(list.size() + 1);
      list.push_back({{"id", group}, {"label", label}, {"selected", d.selected}});
    } else if (d.selected)
      (*existing)["selected"] = true;
  }
  std::stable_sort(list.begin(), list.end(), [](const json &a, const json &b) {
    return a["id"] == "VID_1CA6&PID_1A0B" && b["id"] != "VID_1CA6&PID_1A0B";
  });
  return list;
}
json Player::catalogEntry(const Pack &p) const {
  const auto schemaAvailable = settings_.hasSchema(p.id);
  const auto schemaError = settings_.schemaError(p.id);
  json entry = {{"id", p.id},
          {"name", p.name},
          {"kind", p.kind},
          {"supported", p.supported},
          {"description", p.description},
          {"effectVariantCount", p.effects.size()},
          {"runtimeControls", p.runtimeControls},
          {"supportsMediaBackground", !p.desktopOpacityControl.empty()},
          {"importUpdatePending", importUpdatePending(p)},
          {"importedRevision", p.importedRevision},
          {"schemaAvailable", schemaAvailable},
          {"schemaVersion", schemaAvailable ? 1 : 0},
          {"schemaError", schemaError.empty() ? json(nullptr) : json(schemaError)},
          {"background", p.background.empty() ? json(nullptr) : json(utf8(p.background.wstring()))},
          {"path", utf8(p.directory.wstring())}};
  if (!p.nameEn.empty())
    entry["nameEn"] = p.nameEn;
  if (!p.descriptionEn.empty())
    entry["descriptionEn"] = p.descriptionEn;
  return entry;
}
json Player::listPacks(const json &request) {
  json list = json::array();
  const bool paginated = request.contains("offset");
  const auto cursor = paginated ? request.at("offset") : json(0);
  if (!cursor.is_number_integer() || cursor < 0)
    throw std::runtime_error("Invalid wallpaper catalog offset");
  const auto offset = cursor.get<std::uint64_t>();
  if (offset == 0) {
    if (!request.contains("catalogRefreshRevision")) {
      // A disconnected caller may never poll its ticket. Settle the old
      // snapshot before accepting a fresh request, while sharing in-flight
      // work and keeping previously issued tickets usable.
      if (catalogScan_.valid() &&
          catalogScan_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        auto finished = std::exchange(catalogScan_, {});
        try {
          publishCatalog(*finished.get());
        } catch (const std::exception &failure) {
          diagnostics_.write("WARN", std::string("Unclaimed catalog scan failed: ") + failure.what());
        }
      }
      if (!catalogScan_.valid())
        startCatalogScan();
      return {{"pendingCatalogRevision", catalogRevision_ + 1}};
    }
    const auto &refresh = request.at("catalogRefreshRevision");
    if (!refresh.is_number_integer() || refresh <= 0)
      throw std::runtime_error("Invalid wallpaper catalog refresh revision");
    const auto revision = refresh.get<std::uint64_t>();
    if (revision > catalogRevision_) {
      if (revision != catalogRevision_ + 1 || !catalogScan_.valid())
        throw std::runtime_error("Unknown wallpaper catalog refresh");
      if (catalogScan_.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return {{"pendingCatalogRevision", revision}};
      // Drop the pending ticket even when the scan threw. The last published
      // list remains valid and a later request can start a new scan.
      auto finished = std::exchange(catalogScan_, {});
      publishCatalog(*finished.get());
    }
  } else if (!request.contains("catalogRevision") ||
             !request.at("catalogRevision").is_number_integer() ||
             request.at("catalogRevision") != catalogRevision_) {
    throw std::runtime_error("Wallpaper catalog changed during pagination");
  }
  if (offset > packs_.size())
    throw std::runtime_error("Invalid wallpaper catalog offset");
  if (!paginated) {
    for (const auto &pack : packs_)
      list.push_back(catalogEntry(pack));
    return list;
  }

  // Budget serialized UTF-8 bytes, including JSON escapes. Leave room for
  // the page cursor, envelope and newline under the 64 KiB transport limit.
  constexpr std::size_t PageBytes = 60 * 1024;
  std::size_t bytes = 0;
  auto next = static_cast<std::size_t>(offset);
  for (; next < packs_.size(); ++next) {
    auto entry = catalogEntry(packs_[next]);
    auto size = entry.dump().size() + 1;
    if (size > PageBytes) {
      entry["description"] = "";
      if (entry.contains("descriptionEn"))
        entry["descriptionEn"] = "";
      entry["schemaError"] = nullptr;
      entry["background"] = nullptr;
      size = entry.dump().size() + 1;
      if (size > PageBytes) {
        entry["path"] = nullptr;
        entry["kind"] = "";
        size = entry.dump().size() + 1;
      }
    }
    if (bytes + size > PageBytes)
      break;
    bytes += size;
    list.push_back(std::move(entry));
  }
  json page = json::object();
  page["packs"] = std::move(list);
  page["catalogRevision"] = catalogRevision_;
  page["nextOffset"] = next < packs_.size() ? json(next) : json(nullptr);
  return page;
}
const std::vector<EffectRgb> &Player::activePalette() const {
  return activeAppearance_.resolvedPaletteColors;
}
json Player::listPalettes() const {
  json list = json::array();
  for (const auto &palette : effectPalettePresets())
    list.push_back({{"id", palette.id},
                    {"name", palette.name},
                    {"colors", palette.id == "custom" ? effectPaletteColors_ : palette.colors}});
  return list;
}
void Player::saveSettings() {
  if (preview_)
    return;
  settingsSaved_ = false;
  writeJson(options_.stateDir / L"native-player.json", {{"version", 1},
                                                        {"fps", fps_},
                                                        {"packId", !preservedPackId_.empty() ? preservedPackId_ :
                                                            !firstSubmission_ ? packId_ : firstSubmission_->previous.pack ?
                                                            firstSubmission_->previous.pack->id : std::string{}},
                                                        {"monitorDevice", storedMonitorDevice_},
                                                        {"monitorTargetPath", utf8(monitorIdentity_.path)},
                                                        {"monitorTargetSerial", utf8(monitorIdentity_.serial)},
                                                        {"deviceGroup", mapping_.deviceGroup},
                                                        {"paused", persistedPaused_},
                                                        {"visible", visible_},
                                                        {"hideKeyboardTaskbar", hideKeyboardTaskbar_},
                                                        {"gameInputEnabled", gamePreference_.enabled},
                                                        {"exclusiveDisplay", exclusiveDisplay_}});
  settingsSaved_ = true;
  gamePreferenceSaveFailed_ = false;
}
std::vector<Pack> Player::refreshPacks() {
  auto snapshot = scanWallpaperCatalog(options_.root, options_.stateDir, activeImport() ? activePack_ : std::nullopt,
                                       settings_.catalogSchemas());
  // A synchronous reload has newer directory contents than any scan it supersedes.
  catalogScan_ = {};
  publishCatalog(snapshot);
  return std::move(snapshot.entries); // publishCatalog swapped out the previous catalog.
}
bool Player::canKeepWorker(const Pack &pack) const {
  if (!pack.supported || pack.kind != "native" || !scene_.plugin || !scene_.plugin->active() ||
      !scene_.stagedResources || pluginRecoveryPending_ || reconnectPending_ || deviceRetryAt_ ||
      pack.nativeModule != activeNativeModule_ || pack.usesD3D12 != activeNativeUsesD3D12_ ||
      pack.desktopOpacityControl != activeDesktopControl_ || pack.wakeOnKey != wakeOnKey_)
    return false;
  if (activeImport()) {
    const auto &active = *activePack_;
    if (pack.importedRevision != active.importedRevision || pack.directory != active.directory ||
        pack.resourceDirectory != active.resourceDirectory || pack.settings != active.settings)
      return false;
  } else if (!pack.importedRevision.empty()) {
    return false;
  }
  const auto launch = launchForPack(pack, options_);
  if (scene_.executionPolicy.route != launch.route ||
      scene_.executionPolicy.digest != launch.digest ||
      scene_.executionPolicy.revision != launch.revision)
    return false;
  return nativeResources(pack.resourceDirectory) == scene_.stagedResources;
}
void Player::startCatalogScan() {
  std::packaged_task<std::shared_ptr<WallpaperCatalogSnapshot>()> task(
      [root = options_.root, state = options_.stateDir, active = activeImport() ? activePack_ : std::nullopt,
       schemas = settings_.catalogSchemas()] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        return std::make_shared<WallpaperCatalogSnapshot>(scanWallpaperCatalog(root, state, active, schemas));
      });
  auto future = task.get_future().share();
  // The task holds only value copies and can finish without the player or its window.
  std::thread(std::move(task)).detach();
  catalogScan_ = std::move(future);
}
void Player::publishCatalog(WallpaperCatalogSnapshot &snapshot) {
  auto &listed = snapshot.entries;
  if (firstSubmission_ && firstSubmission_->previous.pack) {
    const auto &old = firstSubmission_->previous.pack->id;
    if (std::any_of(listed.begin(), listed.end(), [&](const Pack &p) {
          return p.id != old && samePackId(p.id, old);
        }))
      throw std::runtime_error("Wallpaper ID conflicts with the pending rollback");
  }
  std::string rejected;
  const auto alias = std::find_if(listed.begin(), listed.end(), [&](const Pack &pack) {
    return pack.id != packId_ && samePackId(pack.id, packId_);
  });
  if (alias != listed.end()) {
    rejected = alias->id;
    listed.erase(alias);
  }
  const auto active = std::find_if(listed.begin(), listed.end(), [&](const Pack &pack) {
    return pack.id == packId_;
  });
  const bool keepActive = active == listed.end() || importUpdatePending(*active);
  // A retained revision discovered before a wallpaper switch must not be listed
  // as the active recovery option for the newly selected wallpaper.
  if (active == listed.end() && snapshot.retainedActive && activeImport() &&
      snapshot.retainedActive->id == activePack_->id &&
      snapshot.retainedActive->directory == activePack_->directory &&
      snapshot.retainedActive->importedRevision == activePack_->importedRevision)
    listed.push_back(std::move(*snapshot.retainedActive));
  // A provisional binding never owns the rollback profile. Even an
  // intervening catalog scan must leave that editor's revision usable.
  const auto retain = firstSubmission_ && firstSubmission_->previous.pack
      ? firstSubmission_->previous.pack->id : keepActive ? packId_ : std::string();
  settings_.adoptCatalog(snapshot.settings, snapshot.unchangedSchemas, retain, rejected);
  packs_.swap(listed);
  ++catalogRevision_;
}
bool Player::importUpdatePending(const Pack &pack) const {
  return activeImport() && activePack_->id == pack.id &&
         !pack.importedRevision.empty() &&
         activePack_->importedRevision != pack.importedRevision;
}
const Pack &Player::requirePack(const std::string &id) const {
  const auto found =
      std::find_if(packs_.begin(), packs_.end(), [&](const Pack &pack) { return pack.id == id; });
  if (found == packs_.end())
    throw std::runtime_error("Wallpaper is not available");
  return *found;
}
static void validateVariantSlots(const VariantPlaybackRules &rules, std::size_t count) {
  if (std::any_of(rules.order.begin(), rules.order.end(),
                  [count](unsigned slot) { return slot > count; }))
    throw std::runtime_error("A playback variant refers to a file missing from manifest.effects");
}
static void validateEffectSettings(const Pack &pack, const PackAppearance &appearance) {
  if (pack.kind != "effekseer" &&
      std::any_of(appearance.dynamicInputs.begin(), appearance.dynamicInputs.end(),
                  [](const auto &input) { return input.has_value(); }))
    throw std::runtime_error("Dynamic inputs require an Effekseer pack");
  if (!appearance.playback || pack.kind == "fireworks")
    return;
  if (pack.kind != "effekseer" || pack.runtimeControls)
    throw std::runtime_error("Variant playback requires a standard CPU Effekseer pack");
  if (pack.declaredEffectSlots == 0 || pack.declaredEffectSlots != pack.effects.size())
    throw std::runtime_error("Variant playback requires distinct files in manifest.effects");
  validateVariantSlots(*appearance.playback, pack.effects.size());
}
void Player::validateLiveUniforms(const PackAppearance &appearance) const {
  if (!appearance.uniforms.empty() &&
      !(scene_.plugin && std::string_view(scene_.plugin->executionMode()) == "data-ordinary"))
    throw std::runtime_error("This wallpaper renderer does not expose material uniforms");
  // For a live data scene the worker independently validates every material.
}
// A new scene receives its initial values at creation. For an existing scene,
// wait for the worker before publishing the new profile or writing it to disk.
static bool usesDesktopAlpha(const std::string &control, const json &values, bool d3d12) {
  return !control.empty() && values.at(control).get<double>() < (d3d12 ? 100. : 1.);
}

HWND Player::desktopShell() const {
  const auto progman = FindWindowW(L"Progman", nullptr);
  // Tests construct the shell on a private desktop and must never ask Explorer to change it.
  if (!options_.headless) {
    const auto shell = GetShellWindow();
    if (!shell || shellWindowPid(progman) != shellWindowPid(shell)) return nullptr;
  }
  return progman;
}

std::string Player::desktopContext() const {
  return " pid=" + std::to_string(GetCurrentProcessId()) + " pack=" + (packId_.empty() ? "-" : packId_) +
         " output=" + desktopRect(outputBounds_) + " dpi=" + std::to_string(GetDpiForWindow(window_)) +
         " renderer=" + (!renderer_.hasRenderTarget() ? "idle" : (renderer_.dx12() ? "dx12" : "dx11")) +
         " elevated=" + std::to_string(processElevated()) + " locked=" + std::to_string(sessionLocked_) +
         " connected=" + std::to_string(hasMonitor_) + " paused=" + std::to_string(paused_) +
         " media=" + std::to_string(mediaLayer_ != nullptr);
}

void Player::deferDesktop(DesktopRecovery::Issue issue) {
  desktopActive_ = true;
  desktopRecovery_.defer(issue);
  desktopLayer_.show(false);
  if (!desktopError_.empty() && error_ == desktopError_) error_.clear();
  desktopError_.clear();
}

bool Player::setDesktopMode(bool transparent,std::string &error) {
  if (options_.importTrial || !usesOutputWindow()) return true;
  auto *output=renderer_.dx12();
  if (transparent) {
    if (!hasMonitor_ || (output ? !output->composes() : !renderer_.device())) {
      error="当前输出不支持桌面透明显示，请连接键盘副屏并启用支持桌面合成的渲染模式。";
      diagnostics_.write("WARN", "desktop-layer unavailable reason=" +
          std::string(!hasMonitor_ ? "no-output" : "no-composition") + desktopContext());
      return false;
    }
    const auto start = GetTickCount64();
    const auto progman = desktopShell();
    const bool placed = desktopLayer_.place(
        window_, outputBounds_, progman, !options_.headless, error,
        [&](HWND target, std::string &bindError) {
          if (options_.headless && testDesktopBindFailures_) {
            --testDesktopBindFailures_;
            bindError = "injected-composition-failure";
            return false;
          }
          return output ? output->retargetComposition(target, bindError)
                        : renderer_.retargetDesktop11(target, bindError);
        }, testInvalidDesktopSibling_, testDesktopAccessDenied_, testDesktopAnchorsDenied_);
    std::string reason = desktopLayer_.diagnostic();
    if (!placed && reason.empty()) reason = error;
    const auto elapsed = GetTickCount64() - start;
    const auto state = !placed ? "failed" : (desktopLayer_.fallback() ? "fallback" : "attached");
    const auto key = std::string(state) + " " + desktopLayer_.mode() + " " + reason + " " + desktopRect(outputBounds_);
    // Keep the last failure deduplicated until the candidate really recovers.
    const bool recovering = placed && (desktopRecovery_.waiting() || desktopRecovery_.confirming());
    if (!recovering && placed && !desktopLayer_.fallback() && elapsed < 250) {
      lastDesktopDiagnostic_.clear();
    } else if (!recovering && lastDesktopDiagnostic_ != key) {
      diagnostics_.write(placed ? "WARN" : "ERROR",
                         std::string("desktop-layer ") + state + " elapsed_ms=" + std::to_string(elapsed) +
                         (reason.empty() ? "" : " reason=" + reason) +
                         desktopContext() + desktopLayer_.describe());
      lastDesktopDiagnostic_ = key;
    }
    if (!placed) {
      if (desktopActive_ && !desktopRecovery_.waiting() && !desktopLayer_.surfaceProblem(outputBounds_) &&
          desktopLayer_.accessBlocked()) {
        error.clear();
        return true;
      }
      // Only a denied placement may defer presentation. Composition, GPU and
      // plugin failures still roll back through the normal transaction.
      if (desktopLayer_.accessBlocked()) {
        deferDesktop();
        error.clear();
        return true;
      }
      if (!desktopActive_) desktopLayer_.reset();
      if (!desktopLayer_.diagnostic().empty())
        error = "无法在所选屏幕上建立透明窗口，请稍后重试。";
      return false;
    }
  } else if (desktopActive_) {
    if (output && output->composes() && !output->retargetComposition(window_,error)) {
      diagnostics_.write("ERROR", "desktop-layer restore-opaque failed reason=" + error +
                         desktopContext() + desktopLayer_.describe());
      return false;
    }
    renderer_.clearDesktop11();
    desktopLayer_.reset();
    lastDesktopDiagnostic_.clear();
  }
  if (!transparent || !shouldShowDesktop()) {
    if (!desktopError_.empty() && error_==desktopError_) error_.clear();
    desktopError_.clear();
  }
  if (!transparent)
    desktopRecovery_.reset();
  else if (desktopRecovery_.placed(desktopLayer_.get()))
    frame_.invalidate(); // Even an idle wallpaper needs a present on its new target.
  desktopActive_=transparent;
  return true;
}

void Player::releaseMediaLayer() {
  if(window_) KillTimer(window_,MediaVideoTimer);
  mediaScene_.reset(); // retire data process before releasing its target
  mediaReady_=false;
  staticMedia_ = {};
  mediaPaused_=false;
  mediaFrames_=0;
  if(mediaLayer_) {
    mediaLayer_->clearDesktop11();
    mediaLayer_.reset();
    frame_.request();
  }
}

void Player::failMedia(std::string issue) {
  // Keep the source identity even for asynchronous video/presentation failures.
  // Allow one delayed retry. Further attempts require changed input or a new output.
  releaseMediaLayer();
  mediaError_ = issue.empty() ? "Background media playback failed" : std::move(issue);
  mediaRetryAt_ = mediaRetryAt_ == FramePacer::Time{}
      ? FramePacer::Clock::now() + std::chrono::seconds(10) : FramePacer::Time::max();
}

void Player::clearMedia() {
  releaseMediaLayer();
  mediaRetryAt_ = {};
  mediaStamp_.reset();
  mediaTarget_=nullptr;
  mediaPath_.clear();
  mediaId_.clear();
  mediaVideo_=false;
  mediaError_.clear();
}

void Player::drawMedia() {
  if(!mediaLayer_ || !mediaScene_) return;
  if (mediaTarget_ && (!outputReady() || !desktopActive_ || mediaTarget_ != desktopLayer_.get())) {
    clearMedia();
    return;
  }
  std::string failure;
  if(!mediaScene_->active()) {
    failure="Background data worker exited: "+mediaScene_->diagnosticSummary();
    if(mediaScene_->renderPending())mediaScene_->pollExitedRender(failure);
    failMedia(std::move(failure));return;
  }
  const auto now=clockSeconds(FramePacer::Clock::now());
  const bool suspend=mediaVideo_&&(paused_||sessionLocked_||!visible_);
  int32_t delay=-1;
  if(suspend&&mediaScene_->renderPending()) {
    if(!mediaScene_->render(nullptr,now,delay,failure,NativePluginSession::SharedFrame11::Discard)) {
      failMedia(std::move(failure));return;
    }
    if(mediaScene_->renderPending()) {SetTimer(window_,MediaVideoTimer,8,nullptr);return;}
  }
  if(suspend!=mediaPaused_) {
    const A75Event event{sizeof(A75Event),static_cast<std::uint32_t>(suspend?A75_PAUSE:A75_RESUME),
      mediaWidth_,mediaHeight_,now,0,0,"","{}"};
    if(!mediaScene_->event(event,failure)) {failMedia(std::move(failure));return;}
    mediaPaused_=suspend;
  }
  if (suspend) {
    // The in-flight render is drained and the worker acknowledged Pause.
    // updateVisibility restarts the timer when playback becomes eligible.
    KillTimer(window_, MediaVideoTimer);
    return;
  }
  // Only the first frame waits for a verified pixel handoff. Repeated video
  // ticks are paced and yield while the data worker owns the shared texture.
  if(mediaVideo_||!mediaReady_) {
    const auto mode=mediaReady_?NativePluginSession::SharedFrame11::Interactive:
                                NativePluginSession::SharedFrame11::Synchronous;
    if(!mediaScene_->render(mediaLayer_->outputTexture(),now,delay,failure,mode)) {
      failMedia(std::move(failure));return;
    }
    if(mediaScene_->renderPending()) {SetTimer(window_,MediaVideoTimer,8,nullptr);return;}
    mediaReady_=true;++mediaFrames_;
  }
  if (mediaTarget_ && (!visible_ || (!mediaVideo_ && !IsWindowVisible(mediaTarget_)))) {
    staticMedia_.hide();
    KillTimer(window_, MediaVideoTimer);
    return;
  }
  if (mediaTarget_ && !mediaVideo_ && !staticMedia_.due(GetTickCount64()))
    return; // Early repair tick or stale WM_TIMER after successful presentation.
  if (mediaTarget_ && !mediaLayer_->present(failure, [this](auto *chain) { return submitWindow(chain); })) {
    failMedia(std::move(failure));
    return;
  }
  if(!mediaTarget_ && preview_) frame_.request();
  unsigned delayMs = mediaVideo_ ? 33 : 0;
  if (mediaTarget_ && !mediaVideo_) {
    using Result = FrameCommit::Result;
    const auto result = mediaLayer_->lastPresentResult() == S_OK ? Result::Accepted
                      : mediaLayer_->presentPending() ? Result::Busy : Result::Occluded;
    delayMs = staticMedia_.complete(result, GetTickCount64());
  }
  if (delayMs) SetTimer(window_, MediaVideoTimer, delayMs, nullptr);
  else KillTimer(window_, MediaVideoTimer);
}

void Player::syncMedia() {
  if(options_.importTrial || !activeProfile_ || !renderer_.hasRenderTarget() ||
     !usesDesktopAlpha(activeDesktopControl_,activeProfile_->values,activeNativeUsesD3D12_) ||
     (usesOutputWindow() && (!outputReady() || !desktopActive_ || !IsWindow(desktopLayer_.get())))) {
    if(mediaLayer_ || !mediaError_.empty()) clearMedia();
    return;
  }
  try {
    const bool changed = mediaConfig_.refresh(options_.root / L"data/interactive-backgrounds.json");
    const auto &id = mediaConfig_.id;
    if (id.empty()) {
      if (mediaLayer_ || !mediaId_.empty()) clearMedia();
      mediaError_ = mediaConfig_.error;
      return;
    }
    // Resolve only validated library media, never arbitrary paths in the mapping.
    const auto it=std::find_if(packs_.begin(),packs_.end(),[&](const Pack &p){
      return p.id==id && p.supported && (p.kind=="image" || p.kind=="video");
    });
    if (it == packs_.end()) {
      if (mediaLayer_ || mediaId_ != id || mediaStamp_) clearMedia();
      mediaId_ = id;
      mediaError_ = "Background media is not in the library";
      return;
    }
    const HWND target=usesOutputWindow()?desktopLayer_.get():nullptr;
    const MediaFileStamp source(it->background);
    const bool same = mediaId_ == id && mediaPath_ == it->background && mediaStamp_ == source &&
                      mediaTarget_ == target && mediaWidth_ == renderer_.width() &&
                      mediaHeight_ == renderer_.height() && mediaVideo_ == (it->kind == "video");
    if (same && mediaLayer_ && (!mediaScene_ || !mediaScene_->active())) {
      failMedia(mediaScene_?"Background data worker exited: "+mediaScene_->diagnosticSummary():"Background data worker unavailable");
      return;
    }
    if (same && mediaLayer_) {
      // Don't reset the retry budget until an asynchronous decoder has stayed healthy.
      if (mediaRetryAt_ != FramePacer::Time{} &&
          FramePacer::Clock::now() - mediaRetryAt_ >= std::chrono::minutes(1))
        mediaRetryAt_ = {};
      return;
    }
    if (!same || changed) {
      clearMedia();
      mediaId_ = id;
      mediaPath_ = it->background;
      mediaStamp_ = source;
      mediaWidth_ = renderer_.width();
      mediaHeight_ = renderer_.height();
      mediaTarget_ = target;
      mediaVideo_ = it->kind == "video";
    } else if (FramePacer::Clock::now() < mediaRetryAt_) {
      return;
    }
    if (!source.regular()) {
      mediaError_ = "Background media file is unavailable";
      return;
    }
    ++mediaLoadAttempts_;
    auto next=std::make_unique<PlayerOutput>();
    auto worker=std::make_unique<NativePluginSession>();
    std::string issue;
    // Linked media previously used neutral placement/appearance rather than
    // the selected pack's interactive profile. Preserve that exact behavior.
    auto media=*it;
    media.settings.clear();
    const auto request=makeBuiltInDataRequest(media,json::object(),false,true,options_.headless);
    if(!next->initialize(nullptr,mediaWidth_,mediaHeight_,true,issue,
                         !options_.headless || options_.hardwareHeadless,gpuPreference_) ||
       (target && !next->retargetDesktop11(target,issue,false)) ||
       !worker->startData(next->device(),request.root,mediaWidth_,mediaHeight_,request.payload,issue)) {
      failMedia(std::move(issue));
      return;
    }
    mediaLayer_=std::move(next);
    mediaScene_=std::move(worker);
    mediaError_.clear();
    if(mediaVideo_) SetTimer(window_,MediaVideoTimer,33,nullptr);
    drawMedia();
  } catch(const std::exception &e) {
    failMedia(e.what());
  }
}

void Player::showDesktopLayer() {
  if (desktopRecovery_.waiting()) return;
  std::string failure;
  const bool show = shouldShowDesktop();
  if (show && desktopLayer_.ownSurface()) {
    // A hidden Explorer child may still be positioned on the previous screen.
    // Let refreshDesktopLayer place it before making it visible again.
    RECT placed{};
    if (!GetWindowRect(desktopLayer_.get(), &placed) || !EqualRect(&placed, &outputBounds_)) {
      desktopLayer_.show(false);
      desktopRecovery_.invalidateFrame();
      return;
    }
  }
  if (!show) desktopRecovery_.invalidateFrame();
  if (desktopLayer_.show(show, &failure)) {
    if (show) {
      const auto problem = desktopLayer_.surfaceProblem(outputBounds_);
      if (problem) failure = problem;
    }
    if (failure.empty()) {
      if (mediaTarget_ && !mediaVideo_ && mediaReady_) {
        if (!show) {
          staticMedia_.hide();
          KillTimer(window_, MediaVideoTimer);
        } else if (staticMedia_.due(GetTickCount64())) {
          drawMedia();
        }
      }
      if (show && !desktopError_.empty()) {
        diagnostics_.write("INFO", "desktop-visibility recovered" + desktopContext() + desktopLayer_.describe());
        if (error_ == desktopError_) error_.clear();
        desktopError_.clear();
      }
      return;
    }
  }
  if (show && desktopLayer_.accessBlocked()) {
    if (!desktopRecovery_.confirming())
      diagnostics_.write("WARN", "desktop-visibility deferred reason=" + failure +
                         desktopContext() + desktopLayer_.describe());
    deferDesktop();
    return;
  }
  if (show && desktopRecovery_.confirming()) {
    deferDesktop(DesktopRecovery::Issue::ShowFailed);
    return;
  }
  const std::string message = "透明窗口显示异常，请稍后重试。";
  if (desktopError_ != message)
    diagnostics_.write("WARN", "desktop-visibility reason=" + failure + desktopContext() + desktopLayer_.describe());
  if (show) error_ = desktopError_ = message;
}

void Player::refreshDesktopLayer(const char *trigger) {
  if (!desktopActive_ || !hasMonitor_ || sessionLocked_) return;
  const bool pending = desktopRecovery_.waiting();
  if (pending && !shouldShowDesktop()) return;
  if (pending && !desktopRecovery_.due() && std::string_view(trigger) != "topology") return;
  const auto previous = desktopLayer_.get();
  const auto problem = desktopLayer_.refreshReason(outputBounds_, shouldShowDesktop());
  // Repair can reuse the same HWND. A frame from before loss of visibility
  // or a change in monitor geometry cannot confirm the repaired surface.
  if (desktopRecovery_.confirming() && problem && std::string_view(problem) != "retry-child")
    desktopRecovery_.invalidateFrame();
  const bool logRepair = !pending && !desktopRecovery_.confirming() && problem && desktopError_.empty() &&
      std::string_view(problem) != "retry-child" && std::string_view(problem) != "order-changed";
  const auto before = logRepair ? desktopLayer_.describe() : std::string();
  std::string failure;
  if (!setDesktopMode(true,failure)) {
    if (pending || desktopRecovery_.confirming()) {
      deferDesktop(desktopLayer_.bindingFailed() ? DesktopRecovery::Issue::BindFailed
                                                : DesktopRecovery::Issue::PlacementFailed);
      return;
    }
    error_=desktopError_=failure;
    // Explorer can restart independently. Keep the top-level control window alive and hidden.
    desktopLayer_.show(false);
    SetTimer(window_,MonitorTopologyTimer,1000,nullptr);
    return;
  }
  if (desktopRecovery_.waiting()) return;
  // Revocation drops the underlay even when the same desktop HWND survives.
  if (pending || previous != desktopLayer_.get() ||
      (!mediaTarget_ && std::string_view(trigger) == "topology"))
    syncMedia();
  showDesktopLayer();
  if (logRepair)
    diagnostics_.write(desktopError_.empty() ? "INFO" : "WARN",
                       std::string("desktop-repair trigger=") + trigger + " reason=" + problem +
                       desktopContext() + " before" + before + " after" + desktopLayer_.describe());
}

void Player::updateProfile(PackSettingsCandidate &profile, const PackAppearance &appearance,
                           std::optional<bool> persist, SceneWorker::SettingsSource source, const char **stage,
                           bool pluginAlreadyApplied, bool *persisted) {
  const bool active = profile.id == packId_;
  if (active && pluginRecoveryPending_)
    throw std::runtime_error(error_);
  if (active && pendingSettings_ && !pluginAlreadyApplied)
    throw CommandCall::SettingsBusy{};
  const bool notify = active && scene_.plugin && activeProfile_->values != profile.values && !pluginAlreadyApplied;
  // Check ordering before switching windows or committing a profile.
  if (notify && !scene_.plugin.settingsReady(source))
    throw CommandCall::SettingsBusy{};
  const bool wasDesktop=desktopActive_;
  const bool changeDesktop=active && !graphicsSuspended_ && !reconnectPending_ && !activeDesktopControl_.empty() &&
      wasDesktop!=usesDesktopAlpha(activeDesktopControl_, profile.values, renderer_.dx12() != nullptr);
  std::string failure;
  if (stage) *stage = "desktop";
  if (changeDesktop && !setDesktopMode(!wasDesktop,failure))
    throw std::runtime_error(failure);
  try {
    // A valid HWND is insufficient. Check the output before accepting a
    // transparent edit, while we can still restore the previous settings.
    if (active && desktopActive_ && !desktopRecovery_.waiting() && shouldShowDesktop()) {
      if (changeDesktop)
        showDesktopLayer();
      else if (!desktopError_.empty() || desktopLayer_.surfaceProblem(outputBounds_))
        refreshDesktopLayer("profile");
      if (!desktopError_.empty()) throw std::runtime_error(desktopError_);
    }
    if (stage) *stage = "plugin";
    if (notify && !deliverPluginEvent(A75_SETTINGS, 0, 0, "", profile.values.dump().c_str()))
      throw std::runtime_error(error_);
    if (persist.has_value()) {
      if (stage) *stage = "commit";
      settings_.commit(profile, *persist);
      if (active && *persist)
        profileSaved_ = true;
      if (persisted) *persisted = *persist;
      profile.stored = *persist;
    }
  } catch (...) {
    if (changeDesktop) {
      if (!setDesktopMode(wasDesktop,failure)) {
        error_=failure;
        diagnostics_.write("ERROR", "desktop-rollback failed reason=" + failure + desktopContext());
      } else {
        diagnostics_.write("INFO", "desktop-rollback restored" + desktopContext());
      }
      updateVisibility();
    }
    if (notify && scene_.plugin)
      deliverPluginEvent(A75_SETTINGS, 0, 0, "", activeProfile_->values.dump().c_str());
    throw;
  }
  if (stage) *stage = "apply";
  if (changeDesktop && usesOutputWindow()) updateVisibility();
  if (active && (!activeProfile_ || activeProfile_->revision != profile.revision ||
                 activeProfile_->values != profile.values))
    applyProfile(profile, appearance);
}
std::string Player::requireSettingsTicket(const json &request) {
  const auto ticket = request.at("clientSettingsRequestId").get<std::string>();
  if (ticket.size() != 32 || ticket.find_first_not_of("0123456789abcdef") != std::string::npos)
    throw std::runtime_error("Invalid wallpaper settings ticket");
  // Ticket replay is scoped to the exact local player and runtime, not merely
  // a pack id. The common dispatch checks these fields against this process.
  if (!request.contains("expectedPlayerPid") || !request.contains("expectedRuntimeRoot"))
    throw std::runtime_error("Wallpaper settings ticket requires player identity");
  return ticket;
}
json Player::findSettingsReceipt(const std::string &ticket, const std::string *fingerprint) const {
  if (pendingSettings_ && pendingSettings_->ticket == ticket) {
    if (fingerprint && pendingSettings_->fingerprint != *fingerprint)
      throw std::runtime_error("Wallpaper settings ticket is already assigned");
    return {{"state", "pending"}, {"clientSettingsRequestId", ticket}, {"packId", pendingSettings_->candidate.id}};
  }
  const auto found = std::find_if(settingsReceipts_.rbegin(), settingsReceipts_.rend(),
                                  [&](const auto &receipt) { return receipt.ticket == ticket; });
  if (found == settingsReceipts_.rend()) {
    if (expiredSettingsTickets_.expired(ticket))
      return {{"state", "unknown"}, {"clientSettingsRequestId", ticket}};
    return nullptr;
  }
  if (fingerprint && found->fingerprint != *fingerprint)
    throw std::runtime_error("Wallpaper settings ticket is already assigned");
  return found->result;
}
json Player::rememberSettingsReceipt(std::string ticket, std::string fingerprint, json result) {
  // At most sixteen recent receipts, each containing an existing size-limited
  // bundle. A client that loses its receipt must reconcile, never retry unknown.
  if (settingsReceipts_.size() >= 16) {
    expiredSettingsTickets_.retire(settingsReceipts_.front().ticket);
    settingsReceipts_.pop_front();
  }
  settingsReceipts_.push_back({std::move(ticket), std::move(fingerprint), result});
  return result;
}
void Player::settingsPreviewReady(const std::string &id) {
  if (preview_ && id == packId_ && !preview_->ready) {
    preview_->ready = true;
    mirror_.follow(window_, options_.previewFollow, options_.rootEndpoint, packId_);
    frame_.request();
  }
}
json Player::beginSettingsTicket(const std::string &ticket, const std::string &fingerprint,
                                PackSettingsCandidate candidate, const PackAppearance &appearance,
                                std::optional<bool> persist, json readyBundle) {
  if (pendingSettings_ || selection_ || !scene_.plugin.settingsReady(SceneWorker::SettingsSource::External))
    return {{"state", "busy"}, {"clientSettingsRequestId", ticket}, {"packId", candidate.id}};
  if (!activeProfile_ || !scene_.plugin || pluginRecoveryPending_ || sessionLocked_ || graphicsSuspended_ ||
      deviceRetryAt_ || GetSystemMetrics(SM_SHUTTINGDOWN))
    throw std::runtime_error("Wallpaper playback changed; refresh before applying settings");
  std::optional<PackSettingsCandidate> stored;
  // A recovery Reset already copied and verified the damaged original in
  // prepare(). Reading it again cannot succeed. commit() verifies the backup
  // still equals the source and that the schema is unchanged before writing.
  PackSettingsStore::ProfileSnapshot storedSnapshot;
  if (candidate.recoveryBackup.empty()) {
    stored = settings_.current(candidate.id);
    storedSnapshot = settings_.profileSnapshot(candidate.id);
  }
  else if (persist != std::optional<bool>(true))
    throw std::runtime_error("Wallpaper settings recovery must persist the verified backup");
  pendingSettings_.emplace(PendingPackSettings{ticket, fingerprint, std::move(candidate), *activeProfile_,
      std::move(stored), storedSnapshot, appearance, persist, std::move(readyBundle), sceneGeneration_});
  scene_.plugin.holdSettings(true);
  issueSettingsCallback(pendingSettings_->candidate.values);
  return findSettingsReceipt(ticket);
}
bool Player::issueSettingsCallback(const json &values) {
  try {
    const auto body = values.dump();
    const A75Event event{sizeof(A75Event), A75_SETTINGS, renderer_.width(), renderer_.height(),
                         scene_.timeline.at(clockSeconds(FramePacer::Clock::now())), 0, 0, "", body.c_str()};
    if (!scene_.plugin || !scene_.plugin->event(event, error_, true)) {
      pluginFailed();
      return false;
    }
  } catch (const std::exception &failure) {
    // The candidate may already have reached the worker during rollback.
    // Retire instead of leaving a permanently held mailbox on serialization failure.
    error_ = failure.what();
    pluginFailed();
    return false;
  }
  if (scene_.plugin.eventPending())
    return true;
  // A Settings callback cannot recursively commit its own patch. It is an
  // acknowledgement of the host's complete candidate, just as before.
  scene_.plugin->takeSettingsPatch();
  return completeSettingsCallback();
}
void Player::cancelSettingsTicket(const std::string &reason) {
  if (!pendingSettings_ || pendingSettings_->persisted)
    return;
  pendingSettings_->cancelled = true;
  pendingSettings_->failure = reason;
}
void Player::retireSettingsTicket(const std::string &reason) {
  if (pendingSettings_) {
    cancelSettingsTicket(reason);
    finishSettingsTicket(pendingSettings_->persisted ? "failed" : "cancelled", reason, false);
  }
  ++sceneGeneration_;
}
void Player::finishSettingsTicket(const char *state, std::string failure, bool releaseHold) {
  if (!pendingSettings_)
    return;
  auto completed = std::move(*pendingSettings_);
  pendingSettings_.reset();
  if (releaseHold)
    scene_.plugin.holdSettings(false);
  json receipt = {{"state", state}, {"clientSettingsRequestId", completed.ticket},
                  {"packId", completed.candidate.id}};
  if (std::string_view(state) == "ready")
    receipt["bundle"] = std::move(completed.readyBundle);
  else {
    receipt["error"] = std::move(failure);
    if (completed.persisted)
      receipt["persisted"] = true;
  }
  rememberSettingsReceipt(std::move(completed.ticket), std::move(completed.fingerprint), std::move(receipt));
  // An acknowledgement for a pre-pause edit can persist its settings but
  // must not advance the frozen scene. Later edits own a fresh transaction.
  if (paused_ && completed.overtakenByPause && completed.sceneGeneration == sceneGeneration_)
    frame_.revoke();
  else if (releaseHold)
    frame_.request();
}
bool Player::completeSettingsCallback() {
  if (!pendingSettings_)
    return true;
  auto &pending = *pendingSettings_;
  if (pending.sceneGeneration != sceneGeneration_ || pending.candidate.id != packId_) {
    finishSettingsTicket("cancelled", "Wallpaper playback changed");
    return false;
  }
  if (pending.rollingBack) {
    const auto failure = pending.failure;
    const bool cancelled = pending.cancelled;
    finishSettingsTicket(cancelled ? "cancelled" : "failed", failure);
    return true;
  }
  const bool desktopBefore = desktopActive_;
  try {
    if (pending.cancelled)
      throw std::runtime_error(pending.failure);
    if (pending.stored) {
      if (!settings_.verifyProfileSnapshot(pending.candidate.id, pending.storedSnapshot, pending.candidate.revision))
        throw std::runtime_error("Wallpaper settings changed; refresh before applying");
      const auto stored = settings_.current(pending.candidate.id);
      if (stored.revision != pending.stored->revision || stored.values != pending.stored->values ||
          !stored.sameSchema(*pending.stored))
        throw std::runtime_error("Wallpaper settings changed; refresh before applying");
    } else {
      settings_.refresh(pending.candidate.id);
    }
    if (!activeProfile_ ||
        activeProfile_->revision != pending.previous.revision || activeProfile_->values != pending.previous.values ||
        !activeProfile_->sameSchema(pending.previous))
      throw std::runtime_error("Wallpaper settings changed; refresh before applying");
    updateProfile(pending.candidate, pending.appearance, pending.persist, SceneWorker::SettingsSource::External,
                  nullptr, true, &pending.persisted);
    settingsPreviewReady(pending.candidate.id);
    finishSettingsTicket("ready");
    return true;
  } catch (const std::exception &failure) {
    // After persistence, or if a host-side rollback failed, do not claim that
    // an old plugin callback alone can restore a coherent scene. Retire and
    // recover playback; the terminal receipt reports whether disk was saved.
    const bool hostDiverged = desktopBefore != desktopActive_ || !activeProfile_ ||
        activeProfile_->revision != pending.previous.revision || activeProfile_->values != pending.previous.values ||
        !activeProfile_->sameSchema(pending.previous);
    if (pending.persisted || hostDiverged) {
      error_ = failure.what();
      finishSettingsTicket("failed", error_);
      pluginFailed();
      return false;
    }
    pending.failure = failure.what();
    pending.rollingBack = true;
    return issueSettingsCallback(pending.previous.values);
  }
}
void Player::applyProfile(const PackSettingsCandidate &profile, const PackAppearance &appearance) {
  liveFrames_.invalidate();
  activeProfile_ = profile;
  syncMedia();
  activeAppearance_ = appearance;
  effectBrightness_ = appearance.brightness;
  effectScale_ = appearance.scale;
  effectIntensity_ = appearance.intensity;
  effectSaturation_ = appearance.saturation;
  effectHue_ = 0;
  effectColor_ = appearance.color;
  effectPalette_ = appearance.palette;
  effectPaletteColors_ = appearance.paletteColors;
  effectSpeed_ = appearance.speed;
  spriteDuration_ = appearance.spriteDuration;
  applyAppearance();
  // The confirmed profile is now active and a new frame is requested.
  // An unsent old-settings frame can be superseded without touching any
  // in-flight bytes. Initial or paused previews retain their existing cadence.
  if (preview_ && preview_->ready && !paused_) preview_->discardPending();
  frame_.invalidate();
}
bool Player::resizeOutput(unsigned width, unsigned height, std::string &error) {
  liveFrames_.invalidate();
  if (std::exchange(testResizeFailure_, false)) {
    error = "Diagnostic output resize failed";
    return false;
  }
  if (!renderer_.device() && !renderer_.dx12()) {
    error = "Graphics output is unavailable";
    return false;
  }
  if (scene_.plugin && !activeNativeModule_.empty() && activeProfile_ && !options_.importTrial) {
    // A size change invalidates the native worker's targets, even on the
    // same display. Use the reconnect lifecycle (including its live
    // profile, first gesture and async deadline), not a synchronous start.
    interruptSelection("Display size changed");
    releaseGraphics();
    idleWidth_ = width;
    idleHeight_ = height;
    reconnectPending_ = true;
    pacer_.reset();
    updateVisibility();
    startReconnect();
    return true;
  }
  if (!renderer_.resize(width, height, error))
    return false;
  dx12PresentCounters_.discardPending();
  if (scene_.plugin) {
    try {
      const auto &pack = activeImport() ? *activePack_ : requirePack(packId_);
      if (activatePack(&pack, error_, true))
        return true;
    } catch (const std::exception &failure) {
      error_ = failure.what();
    }
    pluginFailed();
  }
  return true;
}
void Player::chooseMonitor(bool persistBinding, const std::vector<Monitor> &list) {
  if (sessionLocked_)
    return;
  const auto *chosen = resolveMonitor(list, monitorIdentity_);
  const bool busy = chosen && !options_.headless &&
                    (displayClaims_.legacyConflict(chosen->bounds) ||
                     !displayClaims_.acquire(chosen->identity));
  if (busy) {
    chosen = nullptr;
    SetTimer(window_, MonitorTopologyTimer, 1000, nullptr);
  }
  auto device = chosen ? utf8(chosen->device) : std::string{};
  const bool identityChanged = chosen && hasMonitor_ &&
                               (outputIdentity_.path != chosen->identity.path ||
                                outputIdentity_.serial != chosen->identity.serial);
  const bool outputChanged = device != monitorDevice_ || identityChanged ||
                             (chosen && !EqualRect(&outputBounds_, &chosen->bounds));
  RECT previousBounds{};
  const bool sameOutput = chosen && hasMonitor_ && !identityChanged && monitorDevice_ == device &&
                          GetWindowRect(window_, &previousBounds) &&
                          EqualRect(&previousBounds, &chosen->bounds);
  if (outputChanged) {
    scene_.hasSubmission = false;
    basicFeedback_.clear();
  }
  const bool revoked = hasMonitor_ && (outputChanged || (usesOutputWindow() && !sameOutput));
  if (revoked) {
    invalidateMonitor("Display output changed");
  } else if (!sameOutput) {
    liveFrames_.invalidate();
    interruptSelection("Display output changed");
    resetPluginPointer();
  }
  hasMonitor_ = chosen != nullptr;
  outputBounds_ = chosen ? chosen->bounds : RECT{};
  outputIdentity_ = chosen ? chosen->identity : DisplayIdentity{};
  monitorDevice_ = std::move(device);
  monitorError_.clear();
  if (outputChanged)
    diagnostics_.write(chosen ? "INFO" : "WARN", "display-topology monitors=" +
        std::to_string(list.size()) + " connected=" + std::to_string(hasMonitor_) +
        " output=" + desktopRect(outputBounds_) + " locked=" + std::to_string(sessionLocked_));
  if (chosen && !sessionLocked_) {
    const bool bindingChanged = storedMonitorDevice_ != monitorDevice_ ||
                                monitorIdentity_.path != chosen->identity.path ||
                                (!chosen->identity.serial.empty() &&
                                 monitorIdentity_.serial != chosen->identity.serial);
    storedMonitorDevice_ = monitorDevice_;
    monitorIdentity_.path = chosen->identity.path;
    if (!chosen->identity.serial.empty())
      monitorIdentity_.serial = chosen->identity.serial;
    if (bindingChanged && persistBinding && !offscreenOnly()) {
      try {
        saveSettings();
      } catch (const std::exception &exception) {
        error_ = std::string("Display binding could not be saved: ") + exception.what();
      }
    }
  } else if (!chosen && !options_.headless) {
    if (busy)
      monitorError_ = "键盘副屏可能已由其他播放器占用，正在等待释放。";
    else
      monitorError_ = monitorIdentity_.empty() && !storedMonitorDevice_.empty()
                          ? "请重新选择键盘副屏以确认原有显示设置。"
                          : "无法确认键盘副屏，请重新连接或选择显示器。";
  }
  if (!hasMonitor_ || offscreenOnly()) {
    outputRetryAt_.reset();
    if (!offscreenOnly()) {
      deviceRetryAt_.reset();
      if (!graphicsSuspended_ && !monitorSuspendAt_)
        monitorSuspendAt_ = FramePacer::Clock::now() + MonitorDisconnectGrace;
      if (!revoked)
        stopEffects();
    }
    updateVisibility();
    return;
  }
  if (monitorSuspendAt_ && (pluginRecoveryPending_ || gpuDeviceLost()))
    graphicsSuspended_ = true;
  monitorSuspendAt_.reset();
  RECT r = chosen->bounds;
  unsigned width = r.right - r.left, height = r.bottom - r.top;
  const auto retryOutput = [&](const std::string &error) {
    const bool alreadyRetrying = outputRetryAt_.has_value();
    outputRetryAt_ = FramePacer::Clock::now() +
                     std::chrono::milliseconds(alreadyRetrying ? 1000 : 250);
    monitorError_ = "暂时无法在键盘副屏显示壁纸，正在重试。";
    if (!alreadyRetrying) {
      diagnostics_.write("WARN", error);
      stopEffects();
    }
    updateVisibility();
  };
  if (usesOutputWindow() && !sameOutput &&
      !SetWindowPos(window_, nullptr, r.left, r.top, width, height, SWP_NOACTIVATE | SWP_NOZORDER)) {
    retryOutput("Place keyboard screen window failed: " + std::to_string(GetLastError()));
    return;
  }
  if (!options_.headless && !sameOutput) {
    // Recheck on placement, never in the frame path. Windows can apply the
    // requested coordinates to another target while SetWindowPos is in flight.
    RECT placed{};
    if (!GetWindowRect(window_, &placed) ||
        !matchesOutput(monitors(), outputIdentity_, chosen->device, placed)) {
      invalidateMonitor("Display changed during window placement");
      retryOutput("Cannot verify keyboard display placement");
      return;
    }
  }
  std::string resizeError;
  if (!graphicsSuspended_ && (renderer_.device() || renderer_.dx12()) &&
      (outputRetryAt_ || !renderer_.hasRenderTarget() ||
       renderer_.width() != width || renderer_.height() != height) &&
      !resizeOutput(width, height, resizeError)) {
    retryOutput(resizeError);
    return;
  }
  outputRetryAt_.reset();
  idleWidth_ = width;
  idleHeight_ = height;
  // A failed worker must not be relaunched on reconnect. Resume its fallback
  // through the asynchronous selection path using the new output dimensions.
  if (graphicsSuspended_ && pluginRecoveryPending_) {
    releaseGraphics();
    graphicsSuspended_ = false;
  }
  if (graphicsSuspended_ && !deviceRetryAt_ && !packId_.empty()) {
    // Native scenes prepare off-thread. Data renderers still restore in place.
    deviceRetryAt_ = FramePacer::Clock::now();
    recoverGraphics();
    return;
  }
  if (packId_.empty())
    graphicsSuspended_ = false;
  frame_.invalidate();
  updateVisibility();
  refreshDesktopLayer("topology");
}
bool Player::basicTargetEligible() const {
  if (preview_ || options_.importTrial || !visible_ || !hasMonitor_ || sessionLocked_ ||
      outputRetryAt_ || renderer_.device() || renderer_.dx12() || renderer_.hasRenderTarget())
    return false;
  // Headless tests use the resolved synthetic monitor, never a real window.
  // Before showing a real GDI frame, confirm its HWND still fills the chosen
  // non-primary display. The regular topology binding supplies its identity.
  if (options_.headless && !usesOutputWindow())
    return testMonitors_.has_value();
  RECT bounds{};
  if (!window_ || !GetWindowRect(window_, &bounds) || !EqualRect(&bounds, &outputBounds_))
    return false;
  const HMONITOR monitor = MonitorFromWindow(window_, MONITOR_DEFAULTTONULL);
  MONITORINFOEXW info{};
  info.cbSize = sizeof(info);
  return monitor && GetMonitorInfoW(monitor, reinterpret_cast<MONITORINFO *>(&info)) &&
         !(info.dwFlags & MONITORINFOF_PRIMARY) &&
         EqualRect(&info.rcMonitor, &outputBounds_) &&
         utf8(info.szDevice) == monitorDevice_;
}

void Player::refreshBasicFeedback() {
  if (!basicTargetEligible()) {
    basicFeedback_.release();
    return;
  }
  if (paused_)
    basicFeedback_.clear();
  bool changed = false;
  if (!basicFeedback_.update(idleWidth_, idleHeight_, changed)) {
    if (usesOutputWindow())
      ShowWindow(window_, SW_HIDE);
  } else if (changed && usesOutputWindow()) {
    InvalidateRect(window_, nullptr, FALSE);
  }
}

bool Player::observeSessionLock() {
  // Early logon can precede the session notification service. Do not expose
  // a desktop until both notification registration and the initial query work.
  if (!WTSRegisterSessionNotification(window_, NOTIFY_FOR_THIS_SESSION))
    return true;
  LPWSTR buffer = nullptr;
  DWORD size = 0;
  if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION,
                                  WTSSessionInfoEx, &buffer, &size)) {
    const auto *state = reinterpret_cast<const WTSINFOEXW *>(buffer);
    const auto flags = state && size >= sizeof(*state) && state->Level == 1
                           ? state->Data.WTSInfoExLevel1.SessionFlags : WTS_SESSIONSTATE_UNKNOWN;
    WTSFreeMemory(buffer);
    if (flags == WTS_SESSIONSTATE_LOCK || flags == WTS_SESSIONSTATE_UNLOCK) {
      sessionNotifications_ = true;
      return flags == WTS_SESSIONSTATE_LOCK;
    }
  }
  WTSUnRegisterSessionNotification(window_);
  return true;
}

void Player::withdrawDisplay() {
  // Nothing here may wait for rendering or release a graphics resource.
  if (!options_.headless)
    displayGuard_.configure(window_, {}, {}, false, true);
  resetPluginPointer(false);
  ShowWindow(window_, SW_HIDE);
  desktopLayer_.show(false);
  keyboardTaskbar_.restore();
}

void Player::invalidateMonitor(const char *reason) {
  // Reappearance of the same path does not undo revocation. Keep the saved
  // binding and process claims until the output resources have retired.
  ++monitorGeneration_;
  frame_.revoke();
  scene_.hasSubmission = false;
  hasMonitor_ = false;
  monitorDevice_.clear();
  outputIdentity_ = {};
  outputBounds_ = {};
  outputRetryAt_.reset();
  desktopRecovery_.invalidateFrame();
  withdrawDisplay();
  // The underlay owns a second, host-side swap chain. It must not survive
  // a revoked display generation, even if Explorer later reuses the HWND.
  if (mediaTarget_)
    clearMedia();
  interruptSelection(reason);
  // Display changes revoke dispatch pairs, not physical holds. Raw Input
  // still owns the release (and filters autorepeats) on each keyboard.
  gameInput_.resetEdges();
  stopEffects();
}

void Player::setSessionLocked(bool locked) {
  if (sessionLocked_ == locked)
    return;
  sessionLocked_ = locked;
  resetKeyboardCapture();
  if (locked) {
    invalidateMonitor("Windows session locked");
    updateVisibility();
  } else {
    chooseMonitor(true);
  }
}

void Player::updateVisibility() {
  if (!visible_ || sessionLocked_)
    scene_.hasSubmission = false;
  if (mediaVideo_ && mediaScene_ && mediaPaused_ && visible_ && !paused_ && !sessionLocked_) {
    // Resume on the player thread outside this visibility transition.
    if (!SetTimer(window_, MediaVideoTimer, USER_TIMER_MINIMUM, nullptr))
      PostMessageW(window_, WM_TIMER, MediaVideoTimer, 0);
  }
  gameInput_.suspend(paused_ || !visible_ || sessionLocked_);
  if (!canMirrorFrames()) liveFrames_.close();
  refreshBasicFeedback();
  const bool suspended = paused_ || !visible_ || (!outputReady() && !offscreenOnly());
  if (selection_ && (paused_ || !visible_))
    selection_->firstDown.reset();
  renderer_.setBackgroundPaused(suspended);
  if (scene_.plugin.setSuspended(suspended)) {
    if (paused_ && pendingSettings_)
      pendingSettings_->overtakenByPause = true;
    scene_.timeline.suspend(suspended, clockSeconds(FramePacer::Clock::now()));
    if (suspended)
      frame_.revoke();
    else
      frame_.invalidate();
    sendPluginEvent(suspended ? A75_PAUSE : A75_RESUME);
  }
  if (!pluginPointerEnabled())
    resetPluginPointer();
  if (desktopActive_) showDesktopLayer();
  if (window_ && usesOutputWindow()) {
    const bool showing = !desktopActive_ && visible_ &&
        ((outputReady() && !packId_.empty()) || basicFallbackReady());
    if (!options_.headless) {
      const auto style = GetWindowLongPtrW(window_, GWL_EXSTYLE);
      const bool pointerInteraction = pluginPointerEnabled();
      const auto pointerStyle = pointerInteraction ? style & ~WS_EX_TRANSPARENT
                                                  : style | WS_EX_TRANSPARENT;
      if (style != pointerStyle)
        SetWindowLongPtrW(window_, GWL_EXSTYLE, pointerStyle);
    }
    if (showing != (IsWindowVisible(window_) != FALSE))
      ShowWindow(window_, showing ? SW_SHOWNOACTIVATE : SW_HIDE);
    if (showing && !options_.headless) {
      keepKeyboardAboveTaskbar(window_);
      if (!keyboardZOrderTimer_)
        keyboardZOrderTimer_ = SetTimer(window_, KeyboardZOrderTimer, 400, nullptr) != 0;
    } else if (keyboardZOrderTimer_) {
      KillTimer(window_, KeyboardZOrderTimer);
      keyboardZOrderTimer_ = false;
    }
  }
  refreshDisplayGuard();
  refreshKeyboardTaskbar();
  if (!suspended)
    frame_.request();
}
void Player::refreshDisplayGuard() {
  // Tests must never create the guard worker or install real desktop
  // hooks/clips.
  if (options_.headless || quittingSession_)
    return;
  // A pause can protect a still-visible frame. A lost output cannot.
  displayGuard_.configure(window_, wide(monitorDevice_), monitorIdentity_,
                          exclusiveDisplay_ && visible_ && !packId_.empty(),
                          temporaryPauseOwner_ != nullptr || !outputReady());
}
void Player::refreshKeyboardTaskbar() {
  RECT bounds{};
  if (hideKeyboardTaskbar_ && !quittingSession_ && usesOutputWindow() && visible_ &&
      outputReady() && !packId_.empty() && GetWindowRect(window_, &bounds)) {
    keyboardTaskbarFailed_ = !keyboardTaskbar_.hide(window_, bounds);
  } else {
    keyboardTaskbar_.restore();
    keyboardTaskbarFailed_ = false;
  }
}
void Player::clearInputState() {
  // The relay owns physical holds across scene rebuilds. Rebuilding a
  // scene alone must not swallow the matching up for a reconnect gesture.
  liveFrames_.invalidate();
  basicFeedback_.clear();
  refreshBasicFeedback();
  mirror_.reset();
  // In particular, changing the keyboard or calibration invalidates the
  // source and coordinates of any gesture captured before the rebuild.
  if (selection_)
    selection_->firstDown.reset();
  resetPluginPointer(false);
  frame_.invalidate();
}
void Player::stopEffects() {
  clearInputState();
  if (scene_.plugin)
    sendPluginEvent(A75_INPUT_RESET);
}
void Player::applyAppearance() {
  renderer_.setMediaPlacement(activeAppearance_.backgroundFit,activeAppearance_.backgroundZoom,
                             activeAppearance_.backgroundPanX,activeAppearance_.backgroundPanY);
  renderer_.setBackgroundAppearance(
      activeAppearance_.backgroundBrightness, activeAppearance_.backgroundSaturation,
      activeAppearance_.backgroundHue, activeAppearance_.backgroundColor, activeAppearance_.backgroundStyle==1);
  if (effectIntensity_ == 0)
    stopEffects();
}
bool Player::selectPack(const std::string &id, std::string &error) {
  if (id.empty()) {
    if (firstSubmission_)
      settleFirstSubmission("cancelled", "Playback selection changed", false);
    pendingExecutionPolicy_ = nullptr;
    startupWallpaper_.clear();
    pluginRecoveryPending_ = false;
    reconnectPending_ = false;
    cancelSelection("Playback selection changed");
    stopEffects();
    if (renderer_.hasRenderTarget()) {
      idleWidth_ = renderer_.width();
      idleHeight_ = renderer_.height();
    }
    releaseGraphics();
    deviceRetryAt_.reset();
    runtimeControls_ = false;
    wakeOnKey_ = false;
    packId_.clear();
    activeNativeModule_.clear();
    activeDesktopControl_.clear();
    activeNativeUsesD3D12_ = false;
    activeProfile_.reset();
    profileSaved_ = true;
    activePack_.reset();
    pendingImportedPlayback_.reset();
    revisionSaved_ = true;
    activeAppearance_ = PackAppearance{};
    updateVisibility();
    selections_.clear();
    return true;
  }
  auto found =
      std::find_if(packs_.begin(), packs_.end(), [&](const auto &p) { return p.id == id; });
  if (found == packs_.end() || !found->supported) {
    error = "Wallpaper pack is unavailable or not supported";
    return false;
  }
  // Consent denial is not a successful selection: leave the current scene,
  // queued settings and any pending playback request untouched.
  if (!authorize(*found, error))
    return false;
  pendingExecutionPolicy_ = nullptr;
  cancelSettingsTicket("User selected another wallpaper");
  interruptSelection("Playback selection changed");
  if (!selectCandidate(*found, error))
    return false;
  selections_.clear();
  return true;
}

bool Player::canPrepareSelection(const Pack &pack) const {
  // Native profiles carry author-defined values. PackSettingsStore::migrate
  // returns these unchanged, even when native-player.json has old effect fields.
  // Never let an unrelated legacy field force a synchronous worker launch.
  return pack.kind == "native" && pack.supported && !graphicsSuspended_ && !options_.importTrial;
}

json Player::findSelection(const std::string &ticket) const {
  if (selectionResult_.is_object() && selectionResult_["clientRequestId"] == ticket)
    return selectionResult_;
  for (const auto &result : selectionHistory_)
    if (result["clientRequestId"] == ticket)
      return result;
  return nullptr;
}

void Player::rememberSelection(const json &result) {
  if (!result.is_object() || result["clientRequestId"].get_ref<const std::string &>().empty())
    return;
  constexpr size_t HistorySize = 32;
  selectionHistory_.push_back(result);
  if (selectionHistory_.size() > HistorySize) {
    expiredSelections_.retire(selectionHistory_.front().at("clientRequestId").get_ref<const std::string &>());
    selectionHistory_.pop_front();
  }
}

json Player::selectionReply(json result) const {
  if (result["state"] == "ready") {
    const auto current = selections_.current(result.at("requestId").get<uint64_t>());
    if (firstSubmission_ && current) {
      result["playback"] = firstSubmission_->previous.lastConfirmed;
      result["historical"] = true;
      return result;
    }
    if (current && result["packId"] == packId_) {
      // Preparation is not a visible submission. A deliberately hidden,
      // paused or disconnected selection can still be saved for later.
      if (!paused_ && std::string_view(presentation()) == "prepared") {
        result["state"] = "loading";
        return result;
      }
      result["playback"] = status();
      if (!result.value("settingsSaved", true))
        result["playback"]["settingsSaved"] = false;
    } else {
      result["state"] = "cancelled";
      result["error"] = "Playback selection changed after this request";
    }
  }
  return result;
}

json Player::beginSelection(const std::string &id, bool onlyIfEmpty, const std::string &ticket,
                            SelectionPurpose purpose, const Pack *retained, bool replacePending) {
  if (!ticket.empty()) {
    if (auto known = findSelection(ticket); known.is_object()) {
      if (known["packId"] != id || known["onlyIfEmpty"] != onlyIfEmpty)
        throw std::runtime_error("Wallpaper selection ticket is already assigned");
      return selectionReply(std::move(known));
    }
    if (expiredSelections_.expired(ticket))
      return {{"state", "unknown"}, {"clientRequestId", ticket}};
    expiredSelections_.requireSpace();
  }
  auto decision = [&](const char *state) {
    json result = {{"state", state}, {"clientRequestId", ticket}, {"packId", id},
                   {"onlyIfEmpty", onlyIfEmpty}};
    rememberSelection(result);
    return result;
  };
  // A user's first selection may still be preparing its first frame.
  if (onlyIfEmpty && (selection_ || !packId_.empty() || !preservedPackId_.empty()))
    return decision("skipped");
  if (GetSystemMetrics(SM_SHUTTINGDOWN))
    throw std::runtime_error("Windows session is ending");
  // Resolve authority without cancelling the previous selection. Nothing
  // native can load (even into a hidden candidate) before exact consent.
  std::optional<ExecutableLaunch> execution;
  if (!id.empty()) {
    const auto candidate = std::find_if(packs_.begin(), packs_.end(),
                                        [&](const Pack &pack) { return pack.id == id; });
    const auto *requested = retained ? retained :
        (candidate == packs_.end() ? nullptr : &*candidate);
    // Preserve the existing rule that an absent-ID replacement cancels the
    // prior loading ticket. Only execution-policy refusal must be side-effect free.
    if (requested && requested->supported && requested->kind == "native") {
      execution = launchForPack(*requested, options_);
      if (execution->route == ExecutableRoute::NeedsDecision) {
        pendingExecutionPolicy_ = executionPolicyDescriptor(*execution);
        return {{"state", "needsDecision"}, {"clientRequestId", ticket},
                {"packId", id}, {"digest", execution->digest},
                {"revision", execution->revision}, {"error", execution->error},
                {"executionPolicy", pendingExecutionPolicy_}};
      }
      std::string denial;
      if (!launchAllowed(*execution, denial))
        throw std::runtime_error(denial);
      // A synchronous legacy native route will repeat the same checks.
    }
  }
  const bool direct = purpose == SelectionPurpose::Direct;
  if (firstSubmission_) {
    if (!direct && !(replacePending && !ticket.empty()))
      return {{"state", "busy"}};
    interruptSelection("User chose another wallpaper");
  }
  if (selection_ && !onlyIfEmpty && (direct || (purpose == SelectionPurpose::User &&
      (selection_->purpose == SelectionPurpose::Reconnect || (replacePending && !ticket.empty()))))) {
    // Cancel cooperatively. A driver call can still be outstanding. Bound the
    // number of retiring tasks even during a rapid succession of selections.
    interruptSelection("User chose another wallpaper");
    if (retiringSelection_ && WaitForSingleObject(retiringSelection_.get(), 0) != WAIT_OBJECT_0)
      return {{"state", "busy"}};
    retiringSelection_ = selection_->completed;
    rememberSelection(selectionResult_);
    selectionResult_ = nullptr;
    selection_.reset();
  }
  // Even a missing or legacy replacement supersedes the old request.
  if (id.empty())
    return decision("legacy");
  const auto &pack = retained ? *retained : requirePack(id);
  if (!canPrepareSelection(pack))
    return decision("legacy");
  if (selection_) {
    if (purpose == SelectionPurpose::User && !onlyIfEmpty &&
        (selection_->onlyIfEmpty || selection_->purpose != SelectionPurpose::User))
      cancelSelection("User chose another wallpaper");
    return {{"state", "busy"}};
  }
  if (sessionLocked_ || deviceRetryAt_)
    throw std::runtime_error("Graphics output is unavailable");

  const bool windowed = usesOutputWindow();
  unsigned width = renderer_.hasRenderTarget() ? renderer_.width() : idleWidth_;
  unsigned height = renderer_.hasRenderTarget() ? renderer_.height() : idleHeight_;
  RECT client{};
  if (!renderer_.hasRenderTarget() && windowed && GetClientRect(window_, &client) &&
      client.right > 0 && client.bottom > 0) {
    width = static_cast<unsigned>(client.right);
    height = static_cast<unsigned>(client.bottom);
  }
  pendingExecutionPolicy_ = nullptr;
  PreparedWallpaper prepared;
  if (!execution)
    throw std::runtime_error("Native wallpaper execution policy unavailable");
  const auto authorized = nativeLaunchPolicy(*execution, options_);
  prepared.scene.executionPolicy = authorized;
  prepared.width = width;
  prepared.height = height;
  if (purpose == SelectionPurpose::Reconnect)
    prepared.profile = activeProfile_.value();
  else
    prepared.profile = pack.importedRevision.empty()
        ? settings_.current(id)
        : settings_.previewRegistration(id, pack.directory, pack.settings, pack.kind);
  validateEffectSettings(pack, settings_.evaluate(prepared.profile));
  const bool transparent = usesDesktopAlpha(pack.desktopOpacityControl, prepared.profile.values, pack.usesD3D12);
  LUID adapter{};
  Microsoft::WRL::ComPtr<ID3D12CommandQueue> previousQueue;
  bool createCompositor = pack.usesD3D12 && windowed && options_.testWindow != TestWindow::Shared;
  if (createCompositor) {
    if (auto *compositor = renderer_.dx12(); compositor && compositor->composes() &&
                                              !compositor->alternateAdapter()) {
      createCompositor = false;
      prepared.scene.compositionSurface = compositor->makeCompositionSurface(prepared.error);
      adapter = compositor->compositionAdapter();
      if ((direct || purpose == SelectionPurpose::User) && scene_.plugin && scene_.compositionSurface) {
        if (auto current = scene_.plugin->compositionOutput())
          previousQueue = current->reusableCompositionQueue();
      }
      if (!prepared.scene.compositionSurface)
        prepared.details = "composition_setup_failed=" + prepared.error;
    }
  }
  const auto started = GetTickCount64();
  auto cancel = std::shared_ptr<void>(CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle);
  if (!cancel)
    throw std::runtime_error("Could not create wallpaper cancellation event");
  std::packaged_task<PreparedWallpaper()> task(
      [prepared = std::move(prepared), width, height, windowed, cancel, adapter, transparent, createCompositor, started,
       previousQueue = std::move(previousQueue),
       keepAlive = std::move(startupDevice_), cold = purpose == SelectionPurpose::Startup,
       alpha = !pack.desktopOpacityControl.empty(), preference = gpuPreference_,
       warp = !windowed && !options_.hardwareHeadless, root = pack.resourceDirectory,
       module = pack.nativeModule, use12 = pack.usesD3D12, direct, authorized]() mutable {
    const auto cancelled = [&] { return WaitForSingleObject(cancel.get(), 0) == WAIT_OBJECT_0; };
    if (keepAlive && FAILED(keepAlive->GetDeviceRemovedReason()))
      keepAlive.Reset();
    const auto settings = prepared.profile.values.dump();
    auto &scene = prepared.scene;
    if (!use12) {
      // Never borrow the live D3D11 immediate context on a preparation thread.
      // The detached target and its GPU completion query must finish before
      // the player can acquire this device and attach its own output.
      PlayerOutput scratch;
      if (cancelled() || !scratch.initialize(nullptr, width, height, true, prepared.error, !warp, preference))
        return std::move(prepared);
      scene.stagedResources = nativeResources(root, cancel.get());
      scene.plugin.create();
      const auto initStart = GetTickCount64();
      const bool initialized = !cancelled() &&
          scene.plugin->start(scratch.device(), root, module, width, height, settings,
                              prepared.error, cancel.get(), authorized);
      prepared.details = " dx11-shared_init_ms=" + std::to_string(GetTickCount64() - initStart);
      if (!initialized || cancelled())
        return std::move(prepared);
      const auto frameStart = GetTickCount64();
      if (scratch.validateDetachedFrame([&] {
            return scene.draw(scratch, clockSeconds(FramePacer::Clock::now()), prepared.error);
          }, prepared.error)) {
        prepared.device11 = scratch.device();
        prepared.details += " first_frame_ms=" + std::to_string(GetTickCount64() - frameStart) +
                            " " + scene.plugin->diagnosticSummary();
      }
      return std::move(prepared);
    }
    constexpr ULONGLONG initBudget = 32000;
    const auto prepare = [&](bool composition) {
      prepared.error.clear();
      const auto initStart = GetTickCount64();
      // Preserve the same exact policy for every output/adapter retry.
      scene.executionPolicy = authorized;
      scene.stagedResources = nativeResources(root, cancel.get());
      scene.plugin.create();
      // Both render routes share the manager deadline. Reserve the last
      // 10 seconds for staging, first-frame validation, teardown and IPC.
      const auto elapsed = GetTickCount64() - started;
      if (elapsed >= initBudget) {
        prepared.error = "Wallpaper selection timed out before worker initialization";
        return false;
      }
      const DWORD remaining = static_cast<DWORD>(initBudget - elapsed);
      // The old single-reply protocol has a short deadline and no ticket poll.
      const DWORD timeout = (std::min)(direct ? DWORD{5000} : Dx12InitializeMs, remaining);
      const DWORD grace = direct ? 0 : (std::min)(Dx12SelectionGraceMs, remaining - timeout);
      const bool initialized = composition
          ? scene.plugin->startComposition(adapter, scene.compositionSurface->handle(), root, module,
                                           width, height, settings, prepared.error, alpha,
                                           timeout, cancel.get(), grace, authorized,
                                           cold ? prepared.cancelledDevice.ReleaseAndGetAddressOf() : nullptr,
                                           previousQueue.Get())
          : scene.plugin->start12(prepared.output->device(), root, module, width, height, settings,
                                  prepared.error, timeout, cancel.get(), grace, authorized);
      prepared.details += std::string(composition ? " dx12-composition" : " dx12-shared") +
          "_init_ms=" + std::to_string(GetTickCount64() - initStart);
      if (keepAlive && initialized) {
        const auto local = composition ? scene.plugin->compositionOutput().get() : prepared.output.get();
        prepared.details += " startup_device_reused=" + std::to_string(local && local->device() == keepAlive.Get());
        keepAlive.Reset();
      }
      if (!initialized || cancelled())
        return false;
      const auto frameStart = GetTickCount64();
      const double now = clockSeconds(FramePacer::Clock::now());
      HRESULT present = S_OK;
      const bool ready = composition
          ? scene.plugin->renderComposition(now, scene.plugin.delay, NativePluginSession::CompositionFrame::Validate,
                                            present, prepared.error, cancel.get())
          : scene.plugin->render12(now, scene.plugin.delay,
                [&](ID3D12Resource *surface, ID3D12Fence *fence, UINT64 done, std::string &error) {
                  return prepared.output->copyFrame(surface, fence, done, error)
                      ? FrameHandoff::Completed : FrameHandoff::Failed;
                }, prepared.error, cancel.get());
      prepared.details += " first_frame_ms=" + std::to_string(GetTickCount64() - frameStart);
      if (ready)
        prepared.details += " " + scene.plugin->diagnosticSummary();
      return ready;
    };
    if (cancelled())
      return std::move(prepared);
    const auto setupComposition = [&](const LUID *excluded) {
      const auto outputStart = GetTickCount64();
      prepared.output = std::make_unique<Dx12Output>();
      if (prepared.output->initializeComposition(nullptr, width, height, preference, prepared.error, excluded)) {
        scene.compositionSurface = prepared.output->makeCompositionSurface(prepared.error);
        adapter = prepared.output->compositionAdapter();
      }
      prepared.details += " composition_setup_ms=" + std::to_string(GetTickCount64() - outputStart);
      if (!scene.compositionSurface)
        prepared.details += " composition_setup_failed=" + prepared.error;
    };
    if (createCompositor)
      setupComposition(nullptr);
    if (cancelled())
      return std::move(prepared);
    if (scene.compositionSurface) {
      if (prepare(true))
        return std::move(prepared);
      if (cancelled() || !scene.plugin->canRetryWithOtherOutput() ||
          scene.plugin->stagingBusy() || scene.plugin->initializationTimedOutInPlugin() ||
          GetTickCount64() - started >= initBudget)
        return std::move(prepared);
      if (scene.plugin->compositionDeviceUnsupported()) {
        // Both output routes use the same D3D12CreateDevice call in the worker.
        // Try one other hardware LUID and keep transparent surfaces composited.
        const auto rejected = adapter;
        const auto failure = prepared.error;
        prepared.details += " unsupported_adapter=" + failure;
        scene = {};
        previousQueue.Reset();
        setupComposition(&rejected);
        if (!scene.compositionSurface) {
          prepared.error = failure;
        } else if (!cancelled()) {
          prepared.details += " alternate_adapter=1";
          prepare(true);
        }
        return std::move(prepared);
      }
      if (transparent)
        return std::move(prepared);
      prepared.details += " composition_failed=" + prepared.error;
      scene = {};
    } else if (windowed && transparent) {
      prepared.error = "Graphics output does not support transparent desktop composition. " + prepared.error;
      return std::move(prepared);
    }
    const auto outputStart = GetTickCount64();
    prepared.output = std::make_unique<Dx12Output>();
    if (prepared.output->initialize(nullptr, width, height, warp, preference, prepared.error)) {
      prepared.details += " shared_output_ms=" + std::to_string(GetTickCount64() - outputStart);
      if (!cancelled())
        prepare(false);
      else if (cold)
        prepared.cancelledDevice = prepared.output->device();
    }
    return std::move(prepared);
  });
  auto work = task.get_future();
  auto completed = std::shared_ptr<void>(CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle);
  if (!completed)
    throw std::runtime_error("Could not create wallpaper completion event");
  const auto sequence = selections_.begin();
  if (!sequence)
    throw std::runtime_error("Wallpaper selection sequence exhausted");
  // packaged_task publishes both results and exceptions before returning. Keep
  // the event alive even if shutdown drops the future while the worker exits.
  std::thread([task = std::move(task), completed]() mutable {
    {
      // A cancelled selection may already have dropped its future. Release
      // the task's own reference before admitting another retiring worker.
      auto run = std::move(task);
      run();
    }
    action75::releaseLoadScratch();
    SetEvent(completed.get());
  }).detach();
  rememberSelection(selectionResult_);
  selection_.emplace(WallpaperSelection{sequence, id, pack.resourceDirectory, pack.nativeModule, pack.importedRevision,
                                        authorized, retained ? std::optional<Pack>(*retained) : std::nullopt, width, height,
                                        started, onlyIfEmpty, purpose, std::move(cancel),
                                        std::move(completed), std::move(work)});
  cancelSettingsTicket("Wallpaper selection started");
  diagnostics_.write("INFO", "wallpaper-selection id=" + std::to_string(sequence) + " pack=" + id +
                            " state=loading size=" + std::to_string(width) + "x" + std::to_string(height));
  selectionResult_ = {{"requestId", sequence}, {"state", "loading"}, {"clientRequestId", ticket},
                      {"packId", id}, {"onlyIfEmpty", onlyIfEmpty}};
  return selectionResult_;
}

// An interrupted cold start or fallback remains the last viable choice until
// another wallpaper actually produces a frame. A failed replacement may have
// no active scene to fall back to, especially just after Windows sign-in.
void Player::interruptSelection(const char *reason) {
  if (firstSubmission_) {
    const auto purpose = firstSubmission_->request.purpose;
    const auto id = firstSubmission_->request.id;
    settleFirstSubmission("cancelled", reason);
    // Clearing a provisional output must not discard the startup or
    // recovery intent that we still owe after reconnecting the display.
    if (purpose == SelectionPurpose::Startup)
      startupWallpaper_ = id;
    if (purpose == SelectionPurpose::Recovery) {
      pluginFallback_ = id;
      pluginRecoveryPending_ = true;
    }
    return;
  }
  if (!selection_ || selectionResult_["state"] != "loading")
    return;
  if (selection_->purpose == SelectionPurpose::Recovery) {
    pluginFallback_ = selection_->id;
    pluginRecoveryPending_ = true;
  } else if (selection_->purpose == SelectionPurpose::Startup) {
    startupWallpaper_ = selection_->id;
  }
  cancelSelection(reason);
}

void Player::cancelSelection(const char *reason) {
  if (firstSubmission_)
    settleFirstSubmission("cancelled", reason);
  if (!selection_ || selectionResult_["state"] != "loading")
    return;
  SetEvent(selection_->cancel.get());
  selections_.reject(selection_->attempt);
  diagnostics_.write("INFO", "wallpaper-selection id=" + std::to_string(selection_->attempt) +
      " pack=" + selection_->id + " cancel=" + reason +
      " elapsed_ms=" + std::to_string(GetTickCount64() - selection_->started));
  selectionResult_["state"] = "cancelled";
  selectionResult_["error"] = reason;
  if (selection_->directSelection) {
    selection_->directSelection->set_value({{"ok", false}, {"error", reason}});
    selection_->directSelection.reset();
  }
}

void Player::finishSelection() {
  if (!selection_ || WaitForSingleObject(selection_->completed.get(), 0) != WAIT_OBJECT_0)
    return;
  auto request = std::move(*selection_);
  selection_.reset();
  bool retryPreview = false;
  std::string error;
  std::string details;
  try {
    auto prepared = request.work.get();
    details = std::move(prepared.details);
    if (request.purpose == SelectionPurpose::Startup && selectionResult_["state"] == "cancelled" &&
        startupWallpaper_ == request.id && hasMonitor_ && !sessionLocked_ && !graphicsSuspended_ &&
        !deviceRetryAt_ && !outputRetryAt_ && !monitorSuspendAt_)
      startupDevice_ = std::move(prepared.cancelledDevice);
    if (selectionResult_["state"] == "loading") {
      const auto &pack = request.retained ? *request.retained : requirePack(request.id);
      // Publishing replaces the wrapper atomically, before the catalog refresh.
      // Never confirm a prepared worker for a superseded or removed revision.
      if (!request.revision.empty() && !request.retained &&
          readJson(pack.directory / L"manifest.json").value("_action75Revision", std::string()) != request.revision)
        throw std::runtime_error("Wallpaper version changed while loading");
      RECT client{};
      const bool haveClient = !renderer_.hasRenderTarget() && usesOutputWindow() &&
          GetClientRect(window_, &client) && client.right > 0 && client.bottom > 0;
      const unsigned width = renderer_.hasRenderTarget() ? renderer_.width() :
          haveClient ? static_cast<unsigned>(client.right) : idleWidth_;
      const unsigned height = renderer_.hasRenderTarget() ? renderer_.height() :
          haveClient ? static_cast<unsigned>(client.bottom) : idleHeight_;
      if (sessionLocked_ || graphicsSuspended_ || deviceRetryAt_ || width != request.width ||
          height != request.height || !pack.supported || pack.importedRevision != request.revision ||
          pack.resourceDirectory != request.directory || pack.nativeModule != request.module ||
          (request.onlyIfEmpty && (!packId_.empty() || !preservedPackId_.empty()))) {
        error = "Display output or wallpaper changed while loading";
      } else if (request.purpose == SelectionPurpose::Reconnect) {
        // Reattach exactly the live revision and preview. Never re-register a
        // schema, mark an import as attempted, or persist a temporary profile.
        if (!prepared.error.empty()) {
          error = std::move(prepared.error);
        } else if (activeProfile_ && (activeProfile_->revision != prepared.profile.revision ||
                                     activeProfile_->values != prepared.profile.values ||
                                     !activeProfile_->sameSchema(prepared.profile))) {
          // A preview changed during initialization. The pending intent will
          // take a fresh snapshot on the next pass.
          selectionResult_["state"] = "cancelled";
          selectionResult_["error"] = "Active settings changed during reconnect";
          retryPreview = true;
        } else if (activatePrepared(pack, prepared, error, true)) {
          selectionResult_["state"] = "ready";
          // Keep any newer, unrelated error while the worker was preparing.
          if (!deviceRecoveryError_.empty() && error_ == deviceRecoveryError_)
            error_.clear();
          deviceRecoveryError_.clear();
          pacer_.reset();
          const int keyHandle = request.firstDown ? handleKey(*request.firstDown) : -1;
          if (keyHandle > 0 && request.firstReleased) {
            request.firstDown->down = false;
            handleKey(*request.firstDown);
          }
          if (request.testKeyReply) {
            auto result = status();
            result["keyHandle"] = keyHandle;
            request.testKeyReply->set_value({{"ok", true}, {"result", std::move(result)}});
          }
        }
      } else {
        // An explicitly paused, hidden or disconnected choice can be saved
        // for later. A visible window must acknowledge its first submission.
        const bool wait = usesOutputWindow() && visible_ && !paused_ && hasMonitor_;
        PreviousWallpaper previous;
        if (wait && activeProfile_ && activePack_) {
          previous = {activePack_, activeProfile_, activeAppearance_, pendingImportedPlayback_,
                      pluginFallback_, revisionSaved_, profileSaved_};
          if (selections_.active())
            previous.lastConfirmed = status();
        }
        prepared.deferProfileWrite = wait;
        const auto snapshot = wait ? settings_.profileSnapshot(pack.id) : std::nullopt;
        if (selectCandidate(pack, error, &prepared)) {
          if (wait) {
            previous.scene = std::move(prepared.scene);
            firstSubmission_.emplace(FirstSubmission{std::move(request), std::move(previous), std::move(details), snapshot});
            return;
          }
          acceptSelection(request);
        }
      }
    }
  } catch (const std::exception &failure) {
    error = failure.what();
  }
  if (selectionResult_["state"] == "loading") {
    selectionResult_["state"] = "failed";
    selectionResult_["error"] = error.empty() ? "Wallpaper first frame could not be prepared" : error;
  }
  reportSelection(request, details, retryPreview);
}

void Player::acceptSelection(const WallpaperSelection &request) {
  if (!selections_.accept(request.attempt)) {
    selectionResult_["state"] = "cancelled";
    selectionResult_["error"] = "Wallpaper selection is no longer current";
    return;
  }
  selectionResult_["state"] = "ready";
  if (request.purpose == SelectionPurpose::Recovery) {
    pluginFallback_.clear();
    return;
  }
  const auto reason = request.retained ? error_ : std::string();
  saveSelection();
  if (request.retained) {
    if (error_.empty())
      error_ = "已恢复上一次成功播放的壁纸版本。" + reason;
    try {
      refreshPacks();
    } catch (const std::exception &failure) {
      diagnostics_.write("WARN", failure.what());
    }
  }
}

void Player::reportSelection(WallpaperSelection &request, const std::string &details, bool retryPreview) {
  // Reattaching the exact live wallpaper is not a new user selection.
  if (request.purpose == SelectionPurpose::Reconnect || selectionResult_["state"] != "ready")
    selections_.reject(request.attempt);
  if (request.purpose == SelectionPurpose::Startup && selectionResult_["state"] == "failed")
    error_ = selectionResult_["error"].get<std::string>();
  if (request.purpose == SelectionPurpose::Reconnect && selectionResult_["state"] == "failed") {
    reconnectPending_ = false;
    deviceRetryAt_.reset();
    error_ = selectionResult_["error"].get<std::string>();
    pluginRecoveryPending_ = true;
  }
  if (request.purpose == SelectionPurpose::Recovery && selectionResult_["state"] == "failed" && !deviceRetryAt_) {
    std::string ignored;
    selectPack({}, ignored);
  }
  diagnostics_.write(selectionResult_["state"] == "ready" ? "INFO" : "WARN",
      "wallpaper-selection id=" + std::to_string(request.attempt) + " pack=" + request.id +
      " state=" + selectionResult_["state"].get<std::string>() +
      " elapsed_ms=" + std::to_string(GetTickCount64() - request.started) + " " + details +
      " error=" + selectionResult_.value("error", std::string()));
  if (request.directSelection) {
    if (selectionResult_["state"] == "ready")
      request.directSelection->set_value({{"ok", true}, {"result", status()}});
    else
      request.directSelection->set_value({{"ok", false}, {"error", selectionResult_.at("error")}});
  } else if (request.purpose == SelectionPurpose::Direct && selectionResult_["state"] == "failed") {
    // Tray selections have no IPC caller to receive this failure.
    error_ = selectionResult_.at("error").get<std::string>();
  }
  // A settings-only retry still targets the same live wallpaper. Preserve its
  // first gesture across that retry, never across a lock, disconnect or switch.
  if (retryPreview) {
    startReconnect();
    if (selection_ && selection_->purpose == SelectionPurpose::Reconnect &&
        selection_->id == request.id && selection_->revision == request.revision) {
      selection_->firstDown = std::move(request.firstDown);
      selection_->firstReleased = request.firstReleased;
      selection_->testKeyReply = std::move(request.testKeyReply);
    }
    return;
  }
  // An update gets at most one fallback, to the last confirmed immutable revision.
  if (request.purpose == SelectionPurpose::Startup && !request.retained &&
      !request.revision.empty() && selectionResult_["state"] == "failed" && !deviceRetryAt_) {
    try {
      restoreSelection(request.id, error_, true);
    } catch (const std::exception &failure) {
      diagnostics_.write("WARN", failure.what());
    }
  }
}

void Player::settleDeferredSelection() {
  if (!firstSubmission_)
    return;
  std::string error;
  if (submissionCurrent(error))
    settleFirstSubmission("ready");
  else
    settleFirstSubmission("failed", std::move(error));
}

void Player::settleFirstSubmission(const char *state, std::string error, bool restore) {
  auto pending = std::move(*firstSubmission_);
  firstSubmission_.reset();
  if (testPresentPack_ == pending.request.id) {
    testPresentPack_.clear();
    testPresentDelay_ = {};
  }
  if (std::string_view(state) == "ready") {
    // Preserve the previous profile byte-for-byte while the candidate is
    // provisional. The display can succeed even if storage subsequently fails.
    std::string profileError;
    try {
      const auto &pack = activePack_.value();
      if (!pack.importedRevision.empty())
        settings_.registerPack(pack.id, pack.directory, pack.settings, pack.kind);
      if (!settings_.verifyProfileSnapshot(pending.request.id, pending.profileSnapshot, activeProfile_->revision))
        throw std::runtime_error("Wallpaper settings changed during selection");
      // Load the registered schema's migration and backup state only
      // after the old revision has ceased to be a rollback candidate.
      const auto current = settings_.current(pack.id);
      if (current.revision != activeProfile_->revision || current.values != activeProfile_->values ||
          !current.sameSchema(*activeProfile_))
        throw std::runtime_error("Wallpaper settings changed during selection");
      settings_.commit(activeProfile_.value(), true);
      activeProfile_->stored = true;
    } catch (const std::exception &failure) {
      profileError = failure.what();
    }
    acceptSelection(pending.request);
    if (!profileError.empty()) {
      profileSaved_ = false;
      error_ = "Wallpaper applied, but settings were not saved: " + profileError;
    }
    selectionResult_["settingsSaved"] = settingsSaved_ && profileSaved_;
  } else {
    selectionResult_["state"] = state;
    selectionResult_["error"] = error;
    if (restore) {
      try {
        restorePrevious(pending.previous);
      } catch (const std::exception &failure) {
        std::string ignored;
        selectPack({}, ignored);
        error_ = error + ". Could not restore previous wallpaper: " + failure.what();
        selectionResult_["error"] = error_;
      }
    }
  }
  reportSelection(pending.request, pending.details);
}

void Player::restorePrevious(PreviousWallpaper &previous) {
  if (!previous.pack) {
    std::string ignored;
    selectPack({}, ignored);
    return;
  }
  const auto &pack = *previous.pack;
  frame_.revoke();
  retireSettingsTicket("Wallpaper submission failed");
  resetPluginPointer(false);
  pluginRecoveryPending_ = false;
  pluginFallback_ = std::move(previous.fallback);
  pendingImportedPlayback_ = std::move(previous.pendingRevision);
  revisionSaved_ = previous.revisionSaved;
  profileSaved_ = previous.profileSaved;
  activePack_ = pack;
  if (!pack.importedRevision.empty())
    settings_.registerPack(pack.id, pack.directory, pack.settings, pack.kind);
  std::string error;
  const bool transparent = usesDesktopAlpha(pack.desktopOpacityControl, previous.profile->values, pack.usesD3D12);
  const bool reuse = hasMonitor_ && !sessionLocked_ && !deviceRetryAt_ && renderer_.dx12() &&
                     previous.scene.compositionSurface && previous.scene.plugin && previous.scene.plugin->active() &&
                     setDesktopMode(transparent, error) &&
                     renderer_.dx12()->showComposition(previous.scene.compositionSurface, error);
  if (reuse) {
    scene_ = std::move(previous.scene);
    desktopRecovery_.invalidateFrame();
    dx12PresentCounters_.discardPending();
  } else {
    // An HWND swap chain can have only one owner. Recreate the exact old
    // revision through the normal reconnect path, never the replacement.
    idleWidth_ = renderer_.width();
    idleHeight_ = renderer_.height();
    releaseGraphics();
    reconnectPending_ = pack.kind == "native";
    if (!reconnectPending_)
      deviceRetryAt_ = FramePacer::Clock::now();
  }
  useProfile(pack, *previous.profile, previous.appearance);
  updateVisibility();
  pacer_.reset();
}

bool Player::activatePrepared(const Pack &pack, PreparedWallpaper &prepared, std::string &error,
                              bool reconnect) {
  if (!prepared.scene.plugin || !prepared.scene.plugin->active()) {
    error = "Wallpaper worker exited before activation";
    return false;
  }
  const auto current = reconnect ? activeProfile_.value()
      : prepared.deferProfileWrite && !pack.importedRevision.empty()
          ? settings_.previewRegistration(pack.id, pack.directory, pack.settings, pack.kind)
          : settings_.current(pack.id);
  if (current.revision != prepared.profile.revision || current.values != prepared.profile.values ||
      !current.sameSchema(prepared.profile)) {
    error = "Wallpaper settings changed while loading";
    return false;
  }
  if (pack.usesD3D12 && !prepared.output)
    return activateOnCurrentOutput(&pack, error, reconnect, &prepared);
  if (!pack.usesD3D12 && (!prepared.device11 || FAILED(prepared.device11->GetDeviceRemovedReason()))) {
    error = "Prepared D3D11 output is unavailable";
    return false;
  }

  const auto *previous = renderer_.hasRenderTarget() ? selectedPack() : nullptr;
  const bool previous12 = renderer_.dx12() != nullptr;
  const bool previousComposition = previous12 && renderer_.dx12()->composes();
  const auto width = prepared.width, height = prepared.height;
  releaseGraphics();
  try {
    const bool attached = prepared.device11
        ? renderer_.NativeRenderer::initialize(window_, width, height, !usesOutputWindow(), error,
                                               options_.hardwareHeadless, gpuPreference_, prepared.device11.Get())
        : !usesOutputWindow() ||
        (prepared.output->composes() ? prepared.output->retargetComposition(window_, error)
                                     : prepared.output->attachSharedWindow(window_, error,
                                                                           std::exchange(testAttachFailure_, false)));
    if (attached) {
      if (prepared.output)
        renderer_.adoptDx12(std::move(prepared.output));
      initializePerfStats();
      renderer_.allowBackdropCopy(options_.backdropCopy);
      if (activateOnCurrentOutput(&pack, error, reconnect, &prepared))
        return true;
    }
  } catch (const std::exception &failure) {
    error = failure.what();
  }
  // A partially attached candidate still owns the HWND until its swap chain is released.
  prepared.scene = {};
  prepared.output.reset();
  releaseGraphics();
  std::string rollback;
  if (previous && activeProfile_ &&
      (!initializeOutput(previous12, width, height, false, rollback, previousComposition) ||
       !activateOnCurrentOutput(previous, rollback, true))) {
    error += ". Could not restore previous output: " + rollback;
    scheduleDeviceRecovery(error);
  }
  return false;
}

void Player::saveSelection() {
  startupWallpaper_.clear();
  renderRestartAfter_ = {};
  deviceRetrySeconds_ = 1;
  preservedPackId_.clear();
  missingWallpaper_.reset();
  deviceRecoveryError_.clear();
  error_.clear();
  try {
    saveSettings();
  } catch (const std::exception &failure) {
    error_ = std::string("Wallpaper applied, but settings were not saved: ") + failure.what();
  }
}

void Player::startSavedWallpaper() {
  if (startupWallpaper_.empty() || sessionLocked_ || selection_ || firstSubmission_ || graphicsSuspended_ ||
      (!hasMonitor_ && !offscreenOnly()) ||
      monitorSuspendAt_ || deviceRetryAt_ || outputRetryAt_)
    return;
  const auto id = std::exchange(startupWallpaper_, {});
  try {
    if (restoreSelection(id, error_)) {
      if (!selection_) {
        preservedPackId_.clear();
        saveSettings();
      }
      return;
    }
  } catch (const std::exception &failure) {
    error_ = failure.what();
  }
  diagnostics_.write("WARN", "Could not restore saved wallpaper " + id + ". " + error_);
}

bool Player::authorize(const Pack &pack, std::string &error, const ExecutableLaunchPolicy *prepared) {
  if (pack.kind != "native")
    return true;
  const auto launch = launchForPack(pack, options_);
  if (!launchAllowed(launch, error)) {
    if (launch.route == ExecutableRoute::NeedsDecision)
      pendingExecutionPolicy_ = executionPolicyDescriptor(launch);
    return false;
  }
  if (prepared && (prepared->route != launch.route || prepared->digest != launch.digest ||
                   prepared->revision != launch.revision)) {
    error = "Wallpaper execution authorization changed before presentation";
    return false;
  }
  return true;
}

bool Player::submissionCurrent(std::string &error) {
  try {
    const auto &request = firstSubmission_->request;
    const auto &pack = request.retained ? *request.retained : requirePack(request.id);
    if (selections_.latest() != request.attempt || !pack.supported ||
        pack.importedRevision != request.revision || pack.resourceDirectory != request.directory ||
        pack.nativeModule != request.module || (!request.retained && !request.revision.empty() &&
        readJson(pack.directory / L"manifest.json").value("_action75Revision", std::string()) != request.revision))
      throw std::runtime_error("Wallpaper version changed before submission");
    return authorize(pack, error, &request.executionPolicy);
  } catch (const std::exception &failure) {
    error = failure.what();
    return false;
  }
}

bool Player::selectCandidate(const Pack &pack, std::string &error, PreparedWallpaper *prepared) {
  if (!authorize(pack, error, prepared ? &prepared->scene.executionPolicy : nullptr))
    return false;
  const auto &revision = pack.importedRevision;
  const bool recordPlayback = !options_.importTrial && !preview_ && !revision.empty();
  ImportedPlayback playback;
  if (recordPlayback) {
    try {
      playback = readImportedPlayback(options_.stateDir, pack.id);
    } catch (const std::exception &failure) {
      diagnostics_.write("WARN", failure.what());
    }
    if (!playback.lastSuccessful.empty() && playback.lastSuccessful != revision &&
        playback.attempted != revision) {
      // A restart can recover even if the new version exits the process during activation.
      playback.attempted = revision;
      try {
        writeImportedPlayback(options_.stateDir, pack.id, playback);
      } catch (const std::exception &failure) {
        error = std::string("Could not save wallpaper update recovery information. ") + failure.what();
        return false;
      }
    }
  }
  if (prepared && !prepared->error.empty()) {
    error = std::move(prepared->error);
    return false;
  }
  if (!pack.supported) {
    error = "Wallpaper pack is unavailable or not supported";
    return false;
  }
  const bool registerNow = !revision.empty() && !(prepared && prepared->deferProfileWrite);
  if (registerNow)
    settings_.registerPack(pack.id, pack.directory, pack.settings, pack.kind);
  // An explicit switch still checks the candidate before committing its profile
  // or revision. The temporary target needs no swap chain while the screen is absent.
  const bool temporaryGraphics = graphicsSuspended_;
  bool activated = false;
  try {
    if (prepared)
      activated = activatePrepared(pack, *prepared, error);
    else if (!temporaryGraphics || initializeOutput(pack.usesD3D12,1920,720,true,error))
      activated = activatePack(&pack, error);
  } catch (const std::exception &failure) {
    error = failure.what();
  }
  if (temporaryGraphics)
    releaseGraphics();
  if (!activated) {
    // Failed preparation cannot report success, but a cold output can still
    // provide the separate device-independent key feedback.
    if (!renderer_.hasRenderTarget())
      updateVisibility();
    if (registerNow && importUpdatePending(pack))
      settings_.registerPack(pack.id, activePack_->directory, activePack_->settings, activePack_->kind);
    return false;
  }
  activePack_ = pack;
  profileSaved_ = true;
  pendingImportedPlayback_.reset();
  revisionSaved_ = true;
  if (recordPlayback && playback.lastSuccessful != revision) {
    pendingImportedPlayback_ = ImportedRevision{pack.id, revision};
    // Intentional headless validation has no physical output. Preserve its
    // existing playback-receipt contract, but never let a disconnected
    // monitor's temporary target stand in for the real screen.
    if (offscreenOnly() && !usesOutputWindow() && !temporaryGraphics)
      confirmImportedPlayback();
  }
  return true;
}

void Player::confirmImportedPlayback() {
  if (!pendingImportedPlayback_)
    return;
  const auto pending = std::exchange(pendingImportedPlayback_, std::nullopt);
  if (!activePack_ || activePack_->id != pending->id ||
      activePack_->importedRevision != pending->revision || packId_ != pending->id)
    return;
  try {
    revisionSaved_ = false;
    writeImportedPlayback(options_.stateDir, pending->id, {pending->revision, {}});
    revisionSaved_ = true;
  } catch (const std::exception &failure) {
    diagnostics_.write("WARN", std::string("Wallpaper presented, but the version was not saved. ") +
                                   failure.what());
  }
}
bool Player::resumeCandidate(const Pack &pack, SelectionPurpose purpose,
                             std::string &error, bool retained) {
  if (!canPrepareSelection(pack)) {
    // A live reconnect must preserve the in-memory preview. Never promote a
    // published replacement or save a profile as an incidental fallback.
    if (purpose == SelectionPurpose::Reconnect) {
      error = "The active wallpaper is no longer available for reconnect";
      return false;
    }
    return retained ? selectCandidate(pack, error) : selectPack(pack.id, error);
  }
  const auto result = beginSelection(pack.id, false, {}, purpose, retained ? &pack : nullptr);
  if (result["state"] == "loading")
    return true;
  error = result.value("error", std::string("Wallpaper could not be prepared"));
  return false;
}

bool Player::restoreSelection(const std::string &id, std::string &error, bool previousOnly) {
  ImportedPlayback playback;
  try {
    playback = readImportedPlayback(options_.stateDir, id);
  } catch (const std::exception &failure) {
    diagnostics_.write("WARN", failure.what());
  }
  const auto published = std::find_if(packs_.begin(), packs_.end(),
                                      [&](const Pack &pack) { return pack.id == id; });
  const auto publishedRevision = published == packs_.end() ? std::string{} : published->importedRevision;
  const bool previousAttempt = !playback.attempted.empty() && playback.attempted == publishedRevision;
  std::string publishedError;
  if (previousOnly)
    publishedError = error;
  else if (previousAttempt)
    publishedError = "The previous wallpaper update attempt did not finish successfully";
  else if (published != packs_.end()) {
    try {
      if (resumeCandidate(*published, SelectionPurpose::Startup, publishedError))
        return true;
    } catch (const std::exception &failure) {
      publishedError = failure.what();
    }
  } else
    publishedError = "Wallpaper pack is unavailable or not supported";

  error = publishedError;
  if (playback.lastSuccessful.empty() || playback.lastSuccessful == publishedRevision)
    return false;
  const ImportedRevision fallback{id, playback.lastSuccessful};
  const auto retained = packs(options_.root, &fallback);
  if (retained.empty()) {
    error += ". The last successful wallpaper version is unavailable.";
    return false;
  }
  std::string fallbackError;
  if (!resumeCandidate(retained.front(), SelectionPurpose::Startup, fallbackError, true)) {
    error += ". Could not restore the last successful wallpaper version. " + fallbackError;
    return false;
  }
  if (selection_)
    return true;
  refreshPacks();
  error = "已恢复上一次成功播放的壁纸版本。" + publishedError;
  return true;
}
json Player::protectedImportRevisions(const std::string &id) const {
  json revisions = json::array();
  const auto keep = [&](const std::string &revision) {
    if (!revision.empty() &&
        std::find(revisions.begin(), revisions.end(), revision) == revisions.end())
      revisions.push_back(revision);
  };
  keep(readImportedPlayback(options_.stateDir, id).lastSuccessful);
  if (selection_ && selection_->id == id)
    keep(selection_->revision);
  if (firstSubmission_ && firstSubmission_->previous.pack && firstSubmission_->previous.pack->id == id)
    keep(firstSubmission_->previous.pack->importedRevision);
  if (activePack_ && activePack_->id == id)
    keep(activePack_->importedRevision);
  for (const auto &pack : packs_)
    if (pack.id == id)
      keep(pack.importedRevision);
  return revisions;
}
const Pack *Player::selectedPack() const {
  if (activeImport())
    return &*activePack_;
  auto found = std::find_if(packs_.begin(), packs_.end(),
                            [&](const Pack &pack) { return pack.id == packId_; });
  return found == packs_.end() ? nullptr : &*found;
}
bool Player::initializeOutput(bool use12, unsigned width, unsigned height, bool temporary,
                              std::string &error, bool allowComposition) {
  const bool offscreen = temporary || !usesOutputWindow() || options_.importTrial;
  const bool hardware = temporary || options_.hardwareHeadless || (options_.importTrial && use12);
  if (!renderer_.initialize(window_, width, height, offscreen, error, hardware, gpuPreference_,
                            use12, allowComposition && options_.testWindow != TestWindow::Shared))
    return false;
  diagnostics_.write("INFO", std::string(renderer_.dx12() ? "D3D12 adapter " : "D3D11 adapter ") +
                                utf8(renderer_.adapterName()));
  renderer_.allowBackdropCopy(options_.backdropCopy);
  initializePerfStats();
  return true;
}
bool Player::activatePack(const Pack *found, std::string &error, bool restoringDevice) {
  if (found->kind == "native" && !launchAllowed(launchForPack(*found, options_), error))
    return false;
  const auto activate = [&] {
    bool allowOutputRetry = false;
    if (activateOnCurrentOutput(found, error, restoringDevice, nullptr, &allowOutputRetry))
      return true;
    const auto *output = renderer_.dx12();
    if (!allowOutputRetry || !output || !output->composes() || scene_.plugin || gpuDeviceLost())
      return false;
    // The worker or driver may decline composition. Before a scene has been
    // accepted, use the same D3D12 pack on the existing shared-copy route.
    const auto w = renderer_.width(), h = renderer_.height();
    diagnostics_.write("WARN", "D3D12 composition unavailable: " + error);
    error.clear();
    return initializeOutput(true, w, h, graphicsSuspended_, error, false) &&
           activateOnCurrentOutput(found, error, restoringDevice);
  };
  // The failed DX12 reconnect already released its output but retains the
  // preferred pack ID. A synchronous DX11 fallback needs its own device too.
  if (!renderer_.hasRenderTarget() && !renderer_.device() && !renderer_.dx12() &&
      (!deviceRetryAt_ || restoringDevice || graphicsSuspended_)) {
    unsigned w = idleWidth_, h = idleHeight_;
    RECT rect{};
    if (usesOutputWindow() && GetClientRect(window_, &rect) && rect.right > 0 && rect.bottom > 0) {
      w = static_cast<unsigned>(rect.right);
      h = static_cast<unsigned>(rect.bottom);
    }
    if (!initializeOutput(found->usesD3D12, w, h, graphicsSuspended_, error))
      return false;
    if (activate())
      return true;
    releaseGraphics();
    return false;
  }
  const bool previous12 = renderer_.dx12() != nullptr;
  if (found->usesD3D12 == previous12)
    return activate();
  if (gpuDeviceLost() || !renderer_.hasRenderTarget() ||
      (deviceRetryAt_ && !restoringDevice && !graphicsSuspended_)) {
    error = "Graphics output is unavailable";
    return false;
  }
  const auto w = renderer_.width(), h = renderer_.height();
  const auto *previous = selectedPack();
  // DXGI permits only one flip chain per HWND. Restore the last accepted pack
  // and profile if replacement device creation or first-frame validation fails.
  releaseGraphics();
  try {
    if (initializeOutput(found->usesD3D12, w, h, graphicsSuspended_, error) &&
        activate())
      return true;
  } catch (const std::exception &failure) {
    error = failure.what();
  }
  releaseGraphics();
  std::string rollback;
  if (!initializeOutput(previous12, w, h, graphicsSuspended_, rollback) ||
      (previous && activeProfile_ && !activateOnCurrentOutput(previous, rollback, true))) {
    error += ". Could not restore previous output: " + rollback;
    scheduleDeviceRecovery(error);
  }
  return false;
}
bool Player::activateOnCurrentOutput(const Pack *found, std::string &error, bool restoringDevice,
                                    PreparedWallpaper *prepared, bool *allowOutputRetry) {
  if (allowOutputRetry) *allowOutputRetry = false;
  if (!authorize(*found, error, prepared ? &prepared->scene.executionPolicy : nullptr))
    return false;
  if (gpuDeviceLost()) {
    error = "Graphics device was lost";
    scheduleDeviceRecovery(error);
    return false;
  }
  if (!renderer_.hasRenderTarget() || (deviceRetryAt_ && !restoringDevice && !graphicsSuspended_)) {
    error = "Graphics output is unavailable";
    return false;
  }
  const auto &id = found->id;
  PackSettingsCandidate profile;
  PackAppearance appearance;
  try {
    profile = restoringDevice ? activeProfile_.value() : prepared ? prepared->profile : settings_.current(id);
    if (!profile.authorValues && id == legacyPackId_ && !profile.stored && !legacyAppearance_.empty()) {
      auto legacy = legacyAppearance_;
      if (found->kind == "spriteBurst") {
        legacy["sprite.duration"] = found->sprite.duration;
        const double brightness = legacy.value("effectBrightness", 1.0),
                     intensity = legacy.value("effectIntensity", 1.0);
        if (std::isfinite(brightness) && std::isfinite(intensity)) {
          const double product = brightness * intensity;
          legacy["effectBrightness"] = std::clamp(product, 0.0, 4.0);
          legacy["effectIntensity"] = 1;
          if (product > 4)
            error_ = "The previous combined glow exceeded the new brightness "
                     "range and was limited to its maximum";
        }
      }
      profile = settings_.migrate(id, legacy);
    }
    appearance = restoringDevice ? activeAppearance_ : settings_.evaluate(profile);
    validateEffectSettings(*found, appearance);
  } catch (const std::exception &exception) {
    error = exception.what();
    return false;
  }
  Scene candidate;
  const bool transparent = usesDesktopAlpha(found->desktopOpacityControl, profile.values, found->usesD3D12);
  const auto considerSharedRetry = [&] {
    if (allowOutputRetry && candidate.plugin && !transparent)
      *allowOutputRetry = candidate.plugin->canRetryWithSharedOutput();
  };
  const bool nativePack = found->kind == "native";
  const auto attemptStart = GetTickCount64();
  const auto label = nativePack ? "worker-diagnostic pack=" + id : std::string{};
  if (nativePack) {
    const auto *output = renderer_.dx12();
    diagnostics_.write("INFO", label + " activation=start route=" +
        (output ? (output->composes() ? "dx12-composition" : "dx12-shared") : "dx11-shared") +
        " player_pid=" + std::to_string(GetCurrentProcessId()));
  }
  if (prepared) {
    candidate = std::move(prepared->scene);
  } else if (!candidate.load(*found, renderer_, options_, profile.values, error)) {
    considerSharedRetry();
    if (nativePack)
      diagnostics_.write("WARN", label + " activation=load-failed elapsed_ms=" +
          std::to_string(GetTickCount64() - attemptStart) + " error=" + error);
    return false;
  }
  // Selection can only commit an initialized worker. Never fall back to
  // drawing a plain host frame and treating it as a successful wallpaper.
  if (!candidate.plugin) {
    error = "Wallpaper worker was not initialized";
    return false;
  }
  auto oldBackground = renderer_.takeBackground();
  const auto prepareFirstFrame = [&] {
    renderer_.setMediaPlacement(appearance.backgroundFit,appearance.backgroundZoom,
                               appearance.backgroundPanX,appearance.backgroundPanY);
    renderer_.setBackgroundAppearance(appearance.backgroundBrightness, appearance.backgroundSaturation,
                                      appearance.backgroundHue, appearance.backgroundColor, appearance.backgroundStyle==1);
    return prepared || renderer_.validateFrame([&] {
      if (!candidate.draw(renderer_, clockSeconds(FramePacer::Clock::now()), error))
        return false;
      if (auto backgroundError = renderer_.backgroundError(); !backgroundError.empty()) {
        error = std::move(backgroundError);
        return false;
      }
      return true;
    }, error);
  };
  bool ready = false;
  const bool wasDesktop=desktopActive_;
  try {
    if (prepareFirstFrame() && setDesktopMode(transparent, error)) {
      if (!restoringDevice && !(prepared && prepared->deferProfileWrite)) {
        profile.stored = !options_.importTrial && !preview_;
        settings_.commit(profile, profile.stored);
      }
      // Keep the old surface attached through a possible profile write failure.
      // showComposition restores its previous content if the DComp commit fails.
      ready = !candidate.compositionSurface ||
              renderer_.dx12()->showComposition(candidate.compositionSurface, error);
    }
  } catch (const std::exception &exception) {
    error = exception.what();
  }
  if (!ready) {
    // A plugin's own first-frame failure is not evidence that the output
    // route is incompatible. Only an explicit composition failure can retry.
    considerSharedRetry();
    std::string rollback;
    if (desktopActive_!=wasDesktop) {
      if (!setDesktopMode(wasDesktop,rollback)) error+="; "+rollback;
      updateVisibility();
    }
    renderer_.restoreBackground(std::move(oldBackground));
    if (nativePack)
      diagnostics_.write("WARN", label + " activation=first-frame-or-output-failed elapsed_ms=" +
          std::to_string(GetTickCount64() - attemptStart) + " error=" + error);
    if (gpuDeviceLost())
      scheduleDeviceRecovery(error);
    return false;
  }
  diagnostics_.write("INFO", label + " activation=first-frame-ready elapsed_ms=" +
        std::to_string(GetTickCount64() - attemptStart) + " " + candidate.plugin->diagnosticSummary());
  stopEffects();
  pluginRecoveryPending_ = false;
  reconnectPending_ = false;
  if (packId_ != id)
    pluginFallback_ = packId_;
  retireSettingsTicket("Wallpaper playback changed");
  if (prepared && scene_.compositionSurface && candidate.compositionSurface)
    prepared->scene = std::move(scene_);
  scene_ = std::move(candidate);
  // An in-flight desktop recovery needs a frame from the newly committed
  // scene, even for an imported update that reuses both the id and HWND.
  desktopRecovery_.invalidateFrame();
  dx12PresentCounters_.discardPending();
  useProfile(*found, profile, appearance);
  if (id == legacyPackId_) {
    legacyPackId_.clear();
    legacyAppearance_ = json::object();
  }
  updateVisibility();
  // Validation returned its texture. Request the first real frame even if
  // suspending this scene just revoked the preceding draw.
  frame_.request();
  return true;
}
void Player::useProfile(const Pack &pack, const PackSettingsCandidate &profile, const PackAppearance &appearance) {
  activeNativeModule_ = pack.nativeModule;
  activeDesktopControl_ = pack.desktopOpacityControl;
  activeNativeUsesD3D12_ = pack.usesD3D12;
  runtimeControls_ = pack.runtimeControls;
  wakeOnKey_ = pack.wakeOnKey;
  packId_ = pack.id;
  lastInput_ = std::chrono::steady_clock::now();
  applyProfile(profile, appearance);
}
int Player::handleKey(const KeyEvent &event) {
  if (basicFeedback_.ready() && !basicTargetEligible()) {
    basicFeedback_.release();
    if (usesOutputWindow() && !renderer_.hasRenderTarget())
      ShowWindow(window_, SW_HIDE);
  }
  // Keep cold-start key feedback separate from the prepared scene, retaining
  // the existing reconnect first-gesture contract.
  if (basicFallbackReady() && !paused_ && visible_ &&
      !(selection_ && selection_->purpose == SelectionPurpose::Reconnect)) {
    if (!basicFeedback_.key(event.code, event.x, event.y, event.down))
      return -1;
    refreshBasicFeedback();
    return basicFallbackReady() ? 1 : -1;
  }
  if (!paused_ && visible_ && !sessionLocked_ && hasMonitor_ && selection_ &&
      selection_->purpose == SelectionPurpose::Reconnect && selectionResult_["state"] == "loading") {
    // Preserve only the first gesture during the rebuild, including a matching
    // release. Never replay input into a replacement wallpaper.
    if (event.down && !selection_->firstDown) {
      selection_->firstDown = event;
      selection_->firstReleased = false;
      return 1;
    }
    if (!event.down && selection_->firstDown && selection_->firstDown->code == event.code) {
      selection_->firstReleased = true;
      return 1;
    }
    return -1;
  }
  if (paused_ || !visible_ || !outputReady())
    return -1;
  if (event.down)
    return trigger(event.x, event.y, event.code);
  return scene_.plugin && sendPluginEvent(A75_KEY_UP, event.x, event.y, event.code.c_str()) ? 1 : -1;
}

void Player::pumpGameInput() {
  if (gamePreference_.restorePending &&
      gamePreference_.takeRestore(keyboard_ && !sessionLocked_ && !quittingSession_ &&
                                  mapping_.deviceGroup == input_relay::DeviceGroup &&
                                  keyboard_->selectedDeviceCount() && !processElevated()))
    gameInput_.start();
  // A single pump can consume Ready, a key-down and a disconnect.
  bool activeDuringPump = gameInput_.active();
  gameInput_.pump([this, &activeDuringPump](input_relay::Packet packet) {
    activeDuringPump = true;
    using input_relay::Kind;
    if (packet.kind == Kind::Ready || packet.kind == Kind::Reset) {
      stopEffects();
      return;
    }
    if (sessionLocked_)
      return;
    const auto fn = packet.usage == 0 ? mapping_.fnKey() : std::nullopt;
    const auto* key = packet.usage == 0 ? (fn ? &*fn : nullptr) : mapping_.findUsage(packet.usage);
    if (key) {
      if (packet.kind == Kind::Down)
        ++gameInputDownEvents_;
      else
        ++gameInputUpEvents_;
      physicalKey(InputRoute::Source::Game,
                  {key->code, key->usage, packet.kind == Kind::Down, key->x, key->y, 0, packet.messageTime});
    }
  });
  // Only persist a new opt-in after the elevated helper sent Ready.
  if (gameInput_.active() && gamePreference_.set(true)) {
    try {
      saveSettings();
    } catch (const std::exception &e) {
      gamePreferenceSaveFailed_ = true;
      diagnostics_.write("WARN", std::string("Save game input preference failed: ") + e.what());
    }
  }
  if (activeDuringPump && !gameInput_.active())
    stopEffects();
}

int Player::trigger(float x, float y, const std::string &code) {
  return scene_.plugin && sendPluginEvent(A75_KEY_DOWN, x, y, code.c_str()) ? 1 : -1;
}
json Player::dispatch(const json &request, std::future<json> *directSelection) {
  const auto start = GetTickCount64();
  const char *stage = nullptr;
  std::string profileLog;
  std::optional<double> requestedOpacity;
  try {
    std::string action = request.at("action").get<std::string>();
    if (preview_ && action != "status" && action != "selectPack" &&
        action != "previewPackSettings" && action != "packSettingsRequest" && action != "previewKey" &&
        action != "pause" && action != "resume" && action != "reloadCalibration" && action != "stop")
      throw std::runtime_error("Unsupported preview command");
    if (request.contains("expectedPlayerPid") &&
        request.at("expectedPlayerPid").get<std::uint64_t>() != GetCurrentProcessId())
      throw std::runtime_error(action == "stop" ? "Player identity changed; stop was not applied"
                                                : "Player identity changed");
    if (request.contains("expectedRuntimeRoot") &&
        !matchesRuntimeRoot(fs::u8path(request.at("expectedRuntimeRoot").get<std::string>()),
                            options_.rootEndpoint))
      throw std::runtime_error(action == "stop" ? "Player directory changed; stop was not applied"
                                                : "Player directory changed");
    if (presenter_.unknown()) {
      // No scene callbacks, driver queries, lease transfer or second submit
      // until the exact in-flight attempt has returned. Never acknowledge a
      // pause or hide as complete while delivery is still possible.
      if (action == "stop") {
        stopAfterPresent_ = true;
        presenter_.revoke();
        frame_.revoke();
        withdrawDisplay();
        server_.stopAfterReply();
        return {{"ok", true}, {"result", {{"stopping", true}, {"settling", true}}}};
      }
      if (action == "hide" || (action == "pause" && !request.value("temporary", false))) {
        (action == "pause" ? pauseAfterPresent_ : hideAfterPresent_) = true;
        presenter_.stopRetry();
        return {{"ok", false}, {"settling", true}, {"outcomeUnknown", true},
                {"error", "Waiting for the outstanding display submission to settle"}};
      }
      if (action != "status" && action != "wallpaperSelection" && action != "packSettingsRequest")
        return {{"ok", false}, {"notDispatched", true}, {"presentBusy", true},
                {"error", "Display submission result is unknown"}};
    }
    json result;
    if (action != "status" && action != "watchPreview" && action != "previewGesture" && action != "perfRead" && action != "perfReset" &&
        action != "getPackSettings" && action != "previewPackSettings" && action != "listMonitors" &&
        action != "listPacks" && action != "testTrigger" && action != "wallpaperSelection" &&
        action != "beginWallpaperSelection" && action != "packSettingsRequest")
      diagnostics_.write("INFO", action);
    if (action == "watchPreview" || action == "previewGesture") {
      if (!canMirrorFrames() || request.at("id") != packId_ || packId_.empty())
        throw std::runtime_error("Preview output changed");
      const auto revision = activeProfile_ ? activeProfile_->revision : 0;
      const bool tagged = request.contains("previewEpoch");
      if (tagged && (request.at("previewEpoch") != liveFrames_.epoch() ||
                     request.at("packSettingsRevision") != revision))
        throw std::runtime_error("Preview source changed");
      if (tagged && request.contains("mapping") &&
          (!liveFrames_.active(packId_) || !liveFrames_.matches(wide(request.at("mapping").get<std::string>()))))
        throw std::runtime_error("Preview lease expired");
      if (action == "watchPreview") {
        if (tagged && !request.contains("mapping")) liveFrames_.close();
        const bool fresh = !liveFrames_.active(packId_);
        const auto &name = liveFrames_.open(packId_, revision);
        if (name.empty()) throw std::runtime_error("Cannot share preview frames");
        if (fresh) frame_.request();
        result = {{"mapping", utf8(name)}, {"previewEpoch", liveFrames_.epoch()},
                  {"packSettingsRevision", revision}};
      } else {
        if ((tagged && !request.contains("mapping")) || !liveFrames_.active(packId_))
          throw std::runtime_error("Preview expired");
        const auto key = PreviewStream::key(mapping_, request);
        const bool down = request.at("down").get<bool>();
        if (down) trigger(key.x, key.y, key.code);
        else if (scene_.plugin) sendPluginEvent(A75_KEY_UP, key.x, key.y, key.code.c_str());
        result = {{"accepted", true}};
      }
    } else if (action == "suspendDiagnostics") {
      diagnostics_.suspend(true);
      result = status();
    } else if (action == "resumeDiagnostics") {
      diagnostics_.suspend(false);
      result = status();
    } else if (action == "reloadDirectories") {
      if (firstSubmission_)
        return CommandCall::SettingsBusy{}.reply();
      const auto selected = packId_;
      auto previous = refreshPacks();
      const auto current = std::find_if(packs_.begin(), packs_.end(), [&](const Pack &pack) {
        return pack.id == selected;
      });
      std::string error;
      if (!selected.empty() && (current == packs_.end() || !canKeepWorker(*current)) &&
          !selectPack(selected, error)) {
        packs_ = std::move(previous);
        for (const auto &pack : packs_) {
          const auto &loaded = importUpdatePending(pack) ? *activePack_ : pack;
          settings_.registerPack(pack.id, loaded.directory, loaded.settings, loaded.kind);
        }
        throw std::runtime_error(error);
      }
      result = status();
    } else if (action == "getPackExecutionPolicy" || action == "setPackExecutionPolicy") {
      if (action == "setPackExecutionPolicy") {
        const auto id = request.at("packId").get<std::string>();
        const auto digest = request.at("revisionDigest").get<std::string>();
        const auto revision = request.at("revision").get<std::string>();
        const auto mode = request.at("mode").get<std::string>();
        // Compare the exact already-running/candidate authority, not just ID.
        // New content may be authorized while its predecessor stays healthy.
        // An explicit flip of the same identity must first retire that worker.
        const auto blocked = [&](const ExecutableLaunchPolicy &running) {
          if (running.digest != digest || running.revision != revision) return false;
          return (running.route == ExecutableRoute::ExternalSandbox && mode == "ordinary") ||
                 (running.route == ExecutableRoute::ExternalOrdinary && mode == "sandbox");
        };
        if ((scene_.plugin && scene_.plugin->active() && samePackId(id, packId_) &&
             blocked(scene_.executionPolicy)) ||
            (selection_ && samePackId(id, selection_->id) && blocked(selection_->executionPolicy)) ||
            (firstSubmission_ && firstSubmission_->previous.pack &&
             samePackId(id, firstSubmission_->previous.pack->id) &&
             blocked(firstSubmission_->previous.scene.executionPolicy)))
          throw std::runtime_error("Switch away from this exact wallpaper revision before changing its execution mode");
      }
      result = executionPolicyCommand(request, options_.policyRoot(), options_.policyStateDir());

    } else if (action == "status")
      result = status();
    else if (action == "setGameInput") {
      const bool enable = request.at("enabled").get<bool>();
      if (!keyboard_ || (enable && (processElevated() || mapping_.deviceGroup != input_relay::DeviceGroup)))
        throw std::runtime_error("Game-compatible input requires an ordinary player and Action75");
      gamePreference_.manualRequest();
      if (enable) {
        if (!gameInput_.start())
          return {{"ok", true}, {"result", status()}};
      } else {
        const bool wasActive = gameInput_.active();
        gameInput_.stop();
        if (wasActive)
          stopEffects();
        gamePreference_.set(false);
        gamePreferenceSaveFailed_ = true;
        saveSettings();
      }
      result = status();
    } else if (action == "testMonitor" && options_.headless) {
      // Exercise monitor selection and its timer with a real offscreen device.
      // The optional key is delivered before the main loop can retry recovery.
      const auto name = wide(request.at("device").get<std::string>());
      const auto width = request.value("width", 1920L), height = request.value("height", 720L);
      const auto x = request.value("x", 0L), y = request.value("y", 0L);
      if (width < 1 || width > 4096 || height < 1 || height > 4096 ||
          width * height > 4096 * 2160 || x < -32768 || x > 32767 || y < -32768 || y > 32767)
        throw std::runtime_error("Invalid diagnostic monitor size");
      testInvalidDesktopSibling_ = request.value("invalidDesktopSibling", false);
      testDesktopAccessDenied_ = request.value("desktopAccessDenied", false);
      testDesktopAnchorsDenied_ = request.value("desktopAnchorsDenied", false);
      testDesktopBindFailures_ = request.value("failDesktopBindings", 0u);
      testResizeFailure_ = request.value("failResizeOnce", false);
      if (request.value("topologyChanged", false))
        invalidateMonitor("Display topology changed");
      testMonitors_.emplace();
      if (!name.empty()) {
        const RECT bounds{x, y, x + width, y + height};
        const auto target = wide(request.value("targetPath", utf8(name)));
        const auto serial = wide(request.value("targetSerial", std::string("test-keyboard")));
        testMonitors_->push_back({name, bounds, bounds, request.value("primary", false), {target, serial}});
      }
      chooseMonitor(true);
      result = status();
      if (request.value("firstKey", false)) {
        const auto *key = mapping_.findCode("Space");
        if (!key)
          throw std::runtime_error("Missing diagnostic key mapping");
        result["keyHandle"] = handleKey({key->code, 0, true, key->x, key->y});
      }
    } else if (action == "testResize" && options_.headless) {
      const int width = request.at("width").get<int>(), height = request.at("height").get<int>();
      if (width < 1 || height < 1 || width > 4096 || height > 2160)
        throw std::runtime_error("Invalid diagnostic output size");
      std::string error;
      if (!resizeOutput(width, height, error))
        throw std::runtime_error(error);
      frame_.invalidate();
      result = status();
    } else if (action == "testFirstPresent" && options_.headless && options_.testWindow != TestWindow::None) {
      const auto mode = request.at("result").get<std::string>();
      testPresentDelay_ = {};
      if (mode == "delay" || mode == "delayBusy")
        testPresentDelay_ = {std::clamp(request.at("delayMs").get<DWORD>(), 1ul, 5000ul), mode == "delayBusy"};
      testPresentResult_ = mode == "fail" ? E_FAIL : mode == "busy" ? DXGI_ERROR_WAS_STILL_DRAWING :
                           mode == "occluded" ? DXGI_STATUS_OCCLUDED : S_OK;
      testPresentPack_ = testPresentResult_ == S_OK && !testPresentDelay_.delayMs
          ? std::string() : request.at("id").get<std::string>();
      result = status();
    } else if (action == "testFailWallpaperAttach" && options_.headless &&
               options_.testWindow == TestWindow::Shared) {
      testAttachFailure_ = true;
      result = status();
    } else if (action == "testBasicKey" && options_.headless && testMonitors_ && !preview_) {
      const auto code = request.at("code").get<std::string>();
      const auto fn = code == "Fn" ? mapping_.fnKey() : std::nullopt;
      const auto *key = fn ? &*fn : mapping_.findCode(code);
      if (!basicFallbackReady() || !key || !request.at("down").is_boolean() ||
          handleKey({key->code, 0, request.at("down").get<bool>(), key->x, key->y}) < 0)
        throw std::runtime_error("Basic feedback cannot accept this diagnostic key");
      result = status();
    } else if (action == "testBasicPixels" && options_.headless && testMonitors_ && !preview_) {
      const auto *key = mapping_.findCode("Space");
      if (!basicFallbackReady() || !key)
        throw std::runtime_error("No basic feedback frame is available");
      const auto rgb = [](COLORREF color) -> json {
        if (color == CLR_INVALID)
          throw std::runtime_error("Cannot read the basic GDI backing surface");
        return json::array({GetRValue(color), GetGValue(color), GetBValue(color)});
      };
      result = {{"background", rgb(basicFeedback_.pixel(0, 0))},
                {"key", rgb(basicFeedback_.pixel(key->x, key->y))},
                {"activeKeys", basicFeedback_.count()}};
    } else if (action == "testBasicSessionLock" && options_.headless && testMonitors_ && !preview_) {
      setSessionLocked(request.at("locked").get<bool>());
      result = status();
    } else if (action == "testPluginHitTest" && options_.headless) {
      const auto x = request.at("x").get<float>(), y = request.at("y").get<float>();
      if (!(x >= 0 && x < 1 && y >= 0 && y < 1))
        throw std::runtime_error("Invalid diagnostic hit test position");
      // Exercise the same plugin hit-test policy used by WM_NCHITTEST,
      // without attaching a mouse or accepting a capture.
      const bool hit = hitPlugin(x, y);
      result = status();
      result["hit"] = hit;
    } else if (action == "testFrame" && options_.headless) {
      std::string error;
      if (!renderer_.hasRenderTarget() ||
          !CompositedFrame{renderer_,mediaReady_?mediaLayer_.get():nullptr}.saveFrame(options_.stateDir / L"test-frame.png", error))
        throw std::runtime_error(error.empty() ? "No offscreen frame is available" : error);
      result = {{"framesRendered", framesRendered_}};
      if (diagnosticFrameNumber_) {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        result["firstFrameAfterTrigger"] = {
            {"frameNumber", diagnosticFrameNumber_},
            {"milliseconds", (diagnosticFrameTicks_.QuadPart - diagnosticTriggerTicks_.QuadPart) *
                                 1000.0 / frequency.QuadPart}};
      }
    } else if ((action == "perfReset" || action == "perfRead") && options_.headless && perf_) {
      if (action == "perfReset")
        perf_->reset();
      result = {{"status", status()}, {"performance", perf_->snapshot(renderer_.context())}};
    } else if (action == "refreshDevices") {
      const auto displays = monitors();
      chooseMonitor(true, displays);
      result = {{"monitors", listMonitors(displays)}, {"devices", listDevices(true)}};
    } else if (action == "listMonitors")
      result = listMonitors(monitors());
    else if (action == "listDevices")
      result = listDevices();
    else if (action == "listPalettes")
      result = listPalettes();
    else if (action == "listPacks") {
      result = listPacks(request);
    } else if (action == "getProtectedImportRevisions") {
      result = protectedImportRevisions(request.at("id").get<std::string>());
    } else if (action == "packSettingsRequest") {
      const auto ticket = requireSettingsTicket(request);
      result = findSettingsReceipt(ticket);
      if (result.is_null())
        result = {{"state", "unknown"}, {"clientSettingsRequestId", ticket}};
    } else if (action == "getPackSettings" || action == "setPackSettings" ||
               action == "resetPackSettings" || action == "previewPackSettings") {
      std::string ticket, fingerprint;
      if (request.contains("clientSettingsRequestId")) {
        ticket = requireSettingsTicket(request);
        fingerprint = request.dump();
        if (auto known = findSettingsReceipt(ticket, &fingerprint); !known.is_null())
          return {{"ok", true}, {"result", std::move(known)}};
        expiredSettingsTickets_.requireSpace();
        if (pendingSettings_ || selection_ || firstSubmission_)
          return {{"ok", true}, {"result", {{"state", "busy"}, {"clientSettingsRequestId", ticket},
                                             {"packId", request.at("id")}}}};
      }
      profileLog = "profile action=" + action;
      stage = "lookup";
      const auto id = request.at("id").get<std::string>();
      if (firstSubmission_ && (id == packId_ ||
          (firstSubmission_->previous.pack && id == firstSubmission_->previous.pack->id)))
        return CommandCall::SettingsBusy{}.reply();
      if (!ticket.empty() && id == packId_ && scene_.plugin &&
          !scene_.plugin.settingsReady(SceneWorker::SettingsSource::External))
        return {{"ok", true}, {"result", {{"state", "busy"}, {"clientSettingsRequestId", ticket}, {"packId", id}}}};
      const auto &pack = requirePack(id);
      profileLog += " target=" + id;
      stage = "prepare";
      std::optional<std::uint64_t> expected;
      if (request.contains("expectedRevision")) {
        if (!request["expectedRevision"].is_number_integer() || request["expectedRevision"] < 1)
          throw std::runtime_error("Expected settings revision must be a positive integer");
        expected = request["expectedRevision"].get<std::uint64_t>();
        profileLog += " expected=" + std::to_string(*expected);
      }
      auto candidate = action == "getPackSettings"
                           ? settings_.current(id)
                           : settings_.prepare(id,
                                               action == "resetPackSettings" ? json::object()
                                                                             : request.at("values"),
                                               expected, action == "resetPackSettings");
      profileLog += " revision=" + std::to_string(candidate.revision);
      stage = "validate";
      if (!pack.desktopOpacityControl.empty()) {
        const auto value = candidate.values.find(pack.desktopOpacityControl);
        if (value != candidate.values.end() && value->is_number())
          requestedOpacity = value->get<double>() * (pack.usesD3D12 ? 1.0 : 100.0);
      }
      const auto appearance = settings_.evaluate(candidate);
      validateEffectSettings(importUpdatePending(pack) ? *activePack_ : pack, appearance);
      if (id == packId_ && !graphicsSuspended_)
        validateLiveUniforms(appearance);
      const bool write = action == "setPackSettings" || action == "resetPackSettings";
      // A preview never commits the candidate. Only opt-in clients that already
      // have the schema can skip the full bundle and its size check.
      const bool compact = action == "previewPackSettings" && request.value("compactReply", false);
      // Reads also cancel a live preview. Do not make loading an unchanged
      // profile depend on successfully reordering a window in Explorer.
      const bool update = action != "getPackSettings" || (id == packId_ && activeProfile_ &&
          (candidate.values != activeProfile_->values || candidate.revision != activeProfile_->revision));
      // Serialize and size-check the exact existing reply before a candidate
      // can be persisted. Ticketed requests wrap that bundle in a receipt.
      json ticketBundle;
      if (!ticket.empty()) {
        ticketBundle = compact ? json{{"packId", candidate.id}, {"revision", candidate.revision}}
                               : settings_.bundle(candidate);
        if (update && id == packId_ && activeProfile_ && scene_.plugin && activeProfile_->values != candidate.values) {
          result = beginSettingsTicket(ticket, fingerprint, std::move(candidate), appearance,
                                       write ? std::optional<bool>(true) : std::nullopt, std::move(ticketBundle));
          return {{"ok", true}, {"result", std::move(result)}};
        }
      }
      if (update) {
        try {
          updateProfile(candidate, appearance, write ? std::optional<bool>(true) : std::nullopt,
                        SceneWorker::SettingsSource::External, &stage);
        } catch (const CommandCall::SettingsBusy &busy) {
          return busy.reply();
        }
      }
      stage = "reply";
      settingsPreviewReady(id);
      if (!ticket.empty()) {
        result = rememberSettingsReceipt(ticket, fingerprint, {{"state", "ready"},
            {"clientSettingsRequestId", ticket}, {"packId", candidate.id}, {"bundle", std::move(ticketBundle)}});
      } else if (compact)
        result = {{"packId", candidate.id}, {"revision", candidate.revision}};
      else
        result = settings_.bundle(candidate);
    } else if (action == "reloadCalibration") {
      std::string error;
      if (!mapping_.tryReload(options_.root, error))
        throw std::runtime_error(error);
      gameInput_.resetEdges();
      if (keyboard_)
        keyboard_->setConfig(mapping_);
      stopEffects();
      result = status();
    } else if (action == "beginWallpaperSelection") {
      const auto ticket = request.value("clientRequestId", std::string());
      if (!ticket.empty() && (ticket.size() != 32 || ticket.find_first_not_of("0123456789abcdef") != std::string::npos))
        throw std::runtime_error("Invalid wallpaper selection ticket");
      result = beginSelection(request.at("id").get<std::string>(), request.value("onlyIfEmpty", false), ticket,
                              SelectionPurpose::User, nullptr, request.value("replacePending", false));
    } else if (action == "wallpaperSelection") {
      if (request.contains("clientRequestId")) {
        const auto ticket = request.at("clientRequestId").get<std::string>();
        if (ticket.size() != 32 || ticket.find_first_not_of("0123456789abcdef") != std::string::npos)
          throw std::runtime_error("Invalid wallpaper selection ticket");
        auto found = findSelection(ticket);
        result = found.is_object() ? selectionReply(std::move(found))
                                   : json{{"state", "unknown"}, {"clientRequestId", ticket}};
      } else {
        if (request.at("requestId").get<uint64_t>() != selections_.latest() || selectionResult_.is_null())
          throw std::runtime_error("Wallpaper selection request is no longer current");
        result = selectionReply(selectionResult_);
      }
    } else if (action == "selectPack") {
      if (request.value("onlyIfEmpty", false) &&
          (selection_ || !packId_.empty() || !preservedPackId_.empty()))
        return {{"ok", true}, {"result", status()}};
      const auto id = request.at("id").get<std::string>();
      // The tray and old IPC clients submit the same intent. Only the IPC
      // thread waits for its historical single response. Private preview
      // streams keep their source drain, and disconnected validation stays
      // offscreen without certifying presentation.
      if (!id.empty() && !preview_ && canPrepareSelection(requirePack(id))) {
        auto started = beginSelection(id, false, {}, SelectionPurpose::Direct);
        if (started["state"] != "loading")
          throw std::runtime_error(started.value("error", std::string("Wallpaper selection is busy")));
        if (directSelection)
          *directSelection = selection_->directSelection.emplace().get_future();
        return {{"ok", true}, {"result", std::move(started)}};
      }
      std::string error;
      if (!selectPack(id, error))
        throw std::runtime_error(error);
      if (preview_) {
        preview_->ready = false;
        preview_->discardPending();
      }
      saveSelection();
      result = status();
    } else if (action == "setSettings") {
      const auto &changes = request.at("settings");
      if (!changes.is_object())
        throw std::runtime_error("Settings must be an object");
      const int fps = changes.value("fps", fps_);
      if (fps != 60)
        throw std::runtime_error("Frame rate must be 60");
      const auto group = changes.value("deviceGroup", mapping_.deviceGroup);
      if (group.size() > 1024)
        throw std::runtime_error("Device filter exceeds its limit");
      const bool requireConnectedKeyboard = request.value("requireConnectedKeyboard", false);
      const bool monitorChanged = changes.contains("monitorDevice");
      const auto monitor = changes.value("monitorDevice", storedMonitorDevice_);
      DisplayIdentity chosenIdentity;
      if (changes.contains("exclusiveDisplay") && !changes["exclusiveDisplay"].is_boolean())
        throw std::runtime_error("Exclusive display must be a boolean");
      const bool exclusiveDisplay = changes.value("exclusiveDisplay", exclusiveDisplay_);
      if (changes.contains("hideKeyboardTaskbar") && !changes["hideKeyboardTaskbar"].is_boolean())
        throw std::runtime_error("Hide keyboard taskbar must be a boolean");
      const bool hideKeyboardTaskbar = changes.value("hideKeyboardTaskbar", hideKeyboardTaskbar_);
      if (monitorChanged && !monitor.empty()) {
        const auto all = monitors();
        const auto selected = std::find_if(all.begin(), all.end(), [&](const Monitor &item) {
          return utf8(item.device) == monitor;
        });
        if (selected == all.end())
          throw std::runtime_error("Selected monitor is disconnected");
        if (selected->primary)
          throw std::runtime_error("The primary display cannot be used as "
                                   "keyboard wallpaper output");
        if (resolveMonitor(all, selected->identity) != &*selected)
          throw std::runtime_error("无法确认所选显示器。请确认已使用扩展显示后刷新设备。");
        if (!changes.contains("monitorIdentity") ||
            wide(changes.at("monitorIdentity").get<std::string>()) != selected->identity.path)
          throw std::runtime_error("显示器已变化，请刷新后重新选择。");
        chosenIdentity = selected->identity;
      }
      json legacy = json::object();
      for (auto setting = changes.begin(); setting != changes.end(); ++setting) {
        const auto &key = setting.key();
        if (key == "fps" || key == "monitorDevice" || key == "monitorIdentity" || key == "deviceGroup" ||
            key == "exclusiveDisplay" || key == "hideKeyboardTaskbar")
          continue;
        if (key == "effectBrightness" || key == "effectScale" || key == "effectIntensity" ||
            key == "effectSaturation" || key == "effectColor" || key == "effectPalette" ||
            key == "effectPaletteColors" || key == "effectHue")
          legacy[key] = setting.value();
        else if (key == "effectSpeed")
          legacy["effect.speed"] = setting.value();
        else if (key == "spriteDuration")
          legacy["sprite.duration"] = setting.value();
        else
          throw std::runtime_error("Unknown global setting: " + key);
      }
      if (requireConnectedKeyboard) {
        const auto devices = RawKeyboard::enumerate("");
        if (!devices)
          throw std::runtime_error("无法读取键盘设备，请重试刷新。");
        if (!changes.contains("deviceGroup") || !connectedKeyboardGroup(group, *devices))
          throw std::runtime_error("所选键盘已断开，请连接后刷新设备，或选择其他键盘。");
      }
      std::optional<PackSettingsCandidate> profile;
      PackAppearance appearance;
      if (!legacy.empty()) {
        if (firstSubmission_)
          return CommandCall::SettingsBusy{}.reply();
        if (packId_.empty())
          throw std::runtime_error("Select a wallpaper before changing its appearance");
        profile = settings_.prepare(packId_, settings_.legacyPatch(packId_, legacy));
        appearance = settings_.evaluate(*profile);
        if (!graphicsSuspended_)
          validateLiveUniforms(appearance);
        updateProfile(*profile, appearance, true, SceneWorker::SettingsSource::External);
      }
      const bool rateChanged = fps_ != fps, deviceChanged = mapping_.deviceGroup != group,
                 guardChanged = exclusiveDisplay_ != exclusiveDisplay,
                 taskbarChanged = hideKeyboardTaskbar_ != hideKeyboardTaskbar;
      fps_ = fps;
      mapping_.deviceGroup = group;
      if (deviceChanged) {
        gameInput_.stop();
        gameInput_.resetCapture();
      }
      if (monitorChanged) {
        storedMonitorDevice_ = monitor;
        monitorIdentity_ = std::move(chosenIdentity);
      }
      exclusiveDisplay_ = exclusiveDisplay;
      hideKeyboardTaskbar_ = hideKeyboardTaskbar;
      if ((deviceChanged || requireConnectedKeyboard) && keyboard_)
        keyboard_->setConfig(mapping_);
      if (deviceChanged || monitorChanged)
        stopEffects();
      if (monitorChanged)
        chooseMonitor();
      else {
        if (guardChanged) {
          if (exclusiveDisplay_)
            resetPluginPointer();
          refreshDisplayGuard();
        }
        if (taskbarChanged)
          refreshKeyboardTaskbar();
      }
      if (rateChanged)
        pacer_.reset();
      error_.clear();
      try {
        saveSettings();
      } catch (const std::exception &exception) {
        error_ = std::string("Settings applied for this session: ") + exception.what();
      }
      result = status();
    } else if (action == "pause" || action == "resume") {
      const bool temporary = request.value("temporary", false);
      if (temporary && action == "pause") {
        const DWORD pid = request.at("ownerPid").get<DWORD>();
        if (temporaryPauseOwner_ && temporaryPauseOwnerPid_ != pid &&
            WaitForSingleObject(temporaryPauseOwner_, 0) != WAIT_OBJECT_0)
          throw std::runtime_error("Another manager is calibrating");
        const HANDLE owner = OpenProcess(SYNCHRONIZE, FALSE, pid);
        if (!owner)
          throw std::runtime_error("Cannot watch calibration manager process");
        if (temporaryPauseOwner_)
          CloseHandle(temporaryPauseOwner_);
        temporaryPauseOwner_ = owner;
        temporaryPauseOwnerPid_ = pid;
      } else if (temporary) {
        if (temporaryPauseOwner_ &&
            request.value("ownerPid", temporaryPauseOwnerPid_) == temporaryPauseOwnerPid_) {
          CloseHandle(temporaryPauseOwner_);
          temporaryPauseOwner_ = nullptr;
          temporaryPauseOwnerPid_ = 0;
        }
      } else {
        persistedPaused_ = action == "pause";
      }
      paused_ = persistedPaused_ || temporaryPauseOwner_ != nullptr;
      if (paused_) {
        settleDeferredSelection();
        stopEffects();
      }
      updateVisibility();
      if (preview_ && action == "pause") preview_->discardPending();
      if (!temporary)
        saveSettings();
      result = status();
    } else if (action == "hide" || action == "show") {
      visible_ = action == "show";
      if (!visible_) {
        settleDeferredSelection();
        stopEffects();
      }
      updateVisibility();
      if (preview_ && !visible_) preview_->discardPending();
      saveSettings();
      result = status();
    } else if (action == "previewKey" && preview_) {
      if (request.value("reset", false)) {
        stopEffects();
        result = {{"reset", true}};
      } else {
        if (!preview_->ready || paused_ || !visible_)
          throw std::runtime_error("Preview is inactive");
        const auto key = PreviewStream::key(mapping_, request);
        const bool down = request.at("down").get<bool>();
        const bool accepted = down ? trigger(key.x, key.y, key.code) >= 0
                                   : !scene_.plugin || sendPluginEvent(A75_KEY_UP, key.x, key.y, key.code.c_str());
        result = {{"accepted", accepted}, {"code", key.code}, {"x", key.x}, {"y", key.y}};
      }
    } else if (action == "testPluginEvent" && options_.headless && scene_.plugin) {
      const auto type = request.at("type").get<unsigned>();
      if (type < A75_KEY_DOWN || type > A75_POINTER_UP)
        throw std::runtime_error("Unsupported diagnostic input event");
      // Overflow is handled by a queued reset. Acknowledge that outcome
      // without reporting the discarded edge as accepted to input callers.
      bool resetQueued = false;
      const bool accepted = sendPluginEvent(type, request.value("x", 0.5f), request.value("y", 0.5f),
                                            request.value("code", std::string()).c_str(), &resetQueued);
      if (!accepted && !resetQueued)
        throw std::runtime_error(error_);
      result = status();
      result["inputResetQueued"] = resetQueued;
    } else if (action == "testTrigger" && options_.headless) {
      const auto code = request.at("code").get<std::string>();
      const auto fn = code == "Fn" ? mapping_.fnKey() : std::nullopt;
      const auto *key = fn ? &*fn : mapping_.findCode(code);
      if (!key || scene_.empty() || paused_ || !visible_)
        throw std::runtime_error("Diagnostic key cannot trigger the current state");
      if (request.contains("count") && !request["count"].is_number_integer())
        throw std::runtime_error("Diagnostic count must be an integer");
      const int count = request.value("count", 1);
      if (count < 1 || count > 128)
        throw std::runtime_error("Diagnostic count must be between 1 and 128");
      int handle = -1;
      int accepted = 0;
      LARGE_INTEGER triggerTicks{};
      if (options_.perfStats) {
        diagnosticFrameNumber_ = 0;
        diagnosticTriggerTicks_ = {};
        QueryPerformanceCounter(&triggerTicks);
      }
      for (int i = 0; i < count; ++i) {
        const auto triggered = trigger(key->x, key->y, key->code);
        if (triggered < 0)
          throw std::runtime_error("Diagnostic key could not trigger an effect");
        handle = triggered;
        ++accepted;
      }
      if (accepted > 0)
        diagnosticTriggerTicks_ = triggerTicks;
      result = {{"handle", handle},
                {"x", key->x * renderer_.width()},
                {"y", key->y * renderer_.height()},
                {"effectVariantIndex", -1},
                {"acceptedTriggers", accepted}};
    } else if (action == "stop") {
      cancelSettingsTicket("Player stopping");
      result = {{"stopping", true}};
      server_.stopAfterReply();
    } else
      throw std::runtime_error("Unknown player action");
    return {{"ok", true}, {"result", result}};
  } catch (const std::exception &e) {
    if (stage) {
      profileLog += " stage=" + std::string(stage) + " result=failed elapsed_ms=" +
                    std::to_string(GetTickCount64() - start);
      if (requestedOpacity)
        profileLog += " requestedOpacityPct=" + std::to_string(*requestedOpacity);
      profileLog += " transparent=" + std::to_string(desktopActive_) +
                    " fallback=" + std::to_string(desktopLayer_.fallback()) + desktopContext();
      if (std::string_view(stage) == "desktop")
        profileLog += desktopLayer_.describe() + " detail=" + desktopLayer_.diagnostic();
      profileLog += " reason=";
    }
    diagnostics_.write("ERROR", profileLog + e.what());
    return {{"ok", false}, {"error", e.what()}};
  }
}
void Player::openManager(const wchar_t *argument) {
  if (options_.headless)
    return;
  const fs::path rustManager = options_.root / L"dist/Action75Manager/Action75Manager.exe";
  if (fs::is_regular_file(rustManager)) {
    std::wstring arguments = L"--root \"" + options_.root.wstring() + L"\"";
    if (argument)
      arguments += std::wstring(L" ") + argument;
    SHELLEXECUTEINFOW launch{};
    launch.cbSize = sizeof(launch);
    launch.fMask = SEE_MASK_FLAG_NO_UI;
    launch.lpFile = rustManager.c_str();
    launch.lpParameters = arguments.c_str();
    launch.lpDirectory = options_.root.c_str();
    launch.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&launch))
      error_ = "Cannot open the Rust settings manager";
    return;
  }
  if (argument) {
    error_ = "The settings manager is not installed in this player directory";
    return;
  }
  std::wstring script = (options_.root / L"scripts/open-native-manager.ps1").wstring();
  if (!fs::is_regular_file(script)) {
    error_ = "The settings manager is not installed in this player directory";
    return;
  }
  std::wstring arguments = L"-NoProfile -ExecutionPolicy Bypass -File \"" + script + L"\"";
  SHELLEXECUTEINFOW info{};
  info.cbSize = sizeof(info);
  info.fMask = SEE_MASK_FLAG_NO_UI;
  info.lpFile = L"powershell.exe";
  info.lpParameters = arguments.c_str();
  info.lpDirectory = options_.root.c_str();
  info.nShow = SW_HIDE;
  ShellExecuteExW(&info);
}
void Player::resetPluginPointer(bool cancel) {
  if (!pluginPointerDown_)
    return;
  pluginPointerDown_ = false;
  TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE | TME_CANCEL, window_, 0};
  TrackMouseEvent(&tracking);
  if (GetCapture() == window_)
    ReleaseCapture();
  if (cancel && scene_.plugin)
    sendPluginEvent(A75_INPUT_RESET);
}
bool Player::hitPlugin(float x, float y) {
  bool hit = false;
  // Do not overtake callbacks that are waiting to update the hit geometry.
  return scene_.plugin && !scene_.plugin.pending() &&
         scene_.plugin->hitTest(x, y, hit, error_, true) && hit;
}
bool Player::pluginPointerEnabled() const {
  return scene_.plugin && !desktopActive_ && !options_.headless && visible_ && outputReady() && !paused_;
}
void Player::pluginFailed() {
  if (firstSubmission_) {
    settleFirstSubmission("failed", error_.empty() ? "Wallpaper worker failed before submission" : error_);
    return;
  }
  const bool deviceLost = gpuDeviceLost();
  const bool slowFrame = scene_.plugin && scene_.plugin->renderTimedOut();
  const auto now = FramePacer::Clock::now();
  const bool retryFrame = slowFrame && !deviceLost && !options_.importTrial && !preview_ &&
      activeNativeUsesD3D12_ && activeProfile_ && now >= renderRestartAfter_ &&
      !GetSystemMetrics(SM_SHUTTINGDOWN);
  diagnostics_.write("WARN", "worker-failure pack=" + packId_ +
      " device_lost=" + std::to_string(deviceLost) + " retry_frame=" + std::to_string(retryFrame) +
      " locked=" + std::to_string(sessionLocked_) + " connected=" + std::to_string(hasMonitor_) +
      " selecting=" + std::to_string(selection_.has_value()) + " error=" + error_);
  if (pendingSettings_) {
    const bool cancelled = pendingSettings_->cancelled;
    finishSettingsTicket(cancelled ? "cancelled" : "failed", error_, false);
  }
  ++sceneGeneration_;
  if (deviceLost)
    scheduleDeviceRecovery(error_); // Capture the actual source before destroying its session.
  scene_.plugin.reset();
  resetPluginPointer();
  if (deviceLost)
    return;
  if (retryFrame) {
    // Rebuild the exact active revision with its live settings off-thread.
    // Never replay the input that triggered the hang. A second timeout soon
    // after recovery takes the normal previous-wallpaper fallback.
    renderRestartAfter_ = now + std::chrono::minutes(1);
    deviceRecoveryError_ = error_;
    reconnectPending_ = true;
  } else {
    pluginRecoveryPending_ = !options_.importTrial;
  }
}
void Player::fallBackAfterWallpaperFailure() {
  if (selection_) {
    pluginRecoveryPending_ = true;
    return;
  }
  if (preservedPackId_.empty())
    preservedPackId_ = packId_;
  pluginRecoveryPending_ = false;
  const auto fallback = std::exchange(pluginFallback_, {});
  std::string ignored;
  bool restored = false;
  try {
    if (!fallback.empty() && fallback != packId_) {
      restored = resumeCandidate(requirePack(fallback), SelectionPurpose::Recovery, ignored);
      if (selection_)
        return;
    }
  } catch (const std::exception &failure) {
    diagnostics_.write("WARN", failure.what());
  }
  if (!restored)
    selectPack({}, ignored);
  pluginFallback_.clear();
}
void Player::retryMissingWallpaper(FramePacer::Time now) {
  auto &missing = *missingWallpaper_;
  std::error_code ec;
  if (!fs::is_regular_file(missing.module, ec)) {
    missing.delay = std::min(missing.delay * 2, std::chrono::seconds(8));
    missing.retryAt = now + missing.delay;
    return;
  }
  missingWallpaper_.reset();
  std::string error;
  try {
    refreshPacks();
    if (restoreSelection(preservedPackId_, error) && !selection_)
      preservedPackId_.clear();
  } catch (const std::exception &failure) {
    error = failure.what();
  }
  error_ = std::move(error);
  if (!error_.empty())
    diagnostics_.write("WARN", error_);
}
bool Player::sendPluginEvent(uint32_t type, float x, float y, const char *code, bool *inputResetQueued) {
  if (type == A75_INPUT_RESET)
    frame_.invalidate();
  const auto decision = scene_.plugin.deferInput(type, x, y, code);
  if (inputResetQueued)
    *inputResetQueued = decision == SceneWorker::InputDecision::Overflow;
  if (decision == SceneWorker::InputDecision::Overflow) {
    // The worker has already queued its reset. Drop the matching host
    // state too, without re-entering RawKeyboard from its own callback.
    gameInput_.resetEdges();
    clearInputState();
    return type < A75_KEY_DOWN || type > A75_POINTER_UP;
  }
  return decision == SceneWorker::InputDecision::Queued ||
         deliverPluginEvent(type, x, y, code, "{}", !options_.importTrial);
}
bool Player::deliverPluginEvent(uint32_t type, float x, float y, const char *code, const char *values,
                                bool interactive) {
  const A75Event event{sizeof(A75Event), type, renderer_.width(), renderer_.height(),
                       scene_.timeline.at(clockSeconds(FramePacer::Clock::now())), x, y, code, values};
  if (!scene_.plugin->event(event, error_, interactive)) {
    pluginFailed();
    return false;
  }
  return scene_.plugin.eventPending() || completePluginEvent(type);
}
bool Player::completePluginEvent(uint32_t type) {
  const auto patch = scene_.plugin->takeSettingsPatch();
  if (type == A75_SETTINGS && pendingSettings_)
    return completeSettingsCallback();
  if (!patch.empty() && type >= A75_KEY_DOWN && type <= A75_POINTER_UP && activeProfile_) {
    try {
      const auto valuesPatch = json::parse(patch);
      if (!valuesPatch.is_object())
        throw std::runtime_error("Plugin settings update must be an object");
      for (const auto &item : valuesPatch.items())
        if (!activeProfile_->values.contains(item.key()))
          throw std::runtime_error("Unknown plugin setting");
      auto updated = settings_.prepare(packId_, valuesPatch);
      updateProfile(updated, settings_.evaluate(updated), !options_.importTrial && !preview_,
                    SceneWorker::SettingsSource::InputPatch);
    } catch (const std::exception &exception) {
      error_ = exception.what();
      return false;
    }
  }
  // Positive delays remain authoritative unless the author opts in. Keep the
  // delay nonzero so the pacer still applies its normal frame cap to the wake.
  if (!scene_.plugin.suspended() && (scene_.plugin.delay < 0 ||
      (wakeOnKey_ && (type == A75_KEY_DOWN || type == A75_KEY_UP) &&
       std::chrono::milliseconds(scene_.plugin.delay) > FramePacer::period(renderFps()))))
    frame_.request();
  return true;
}
std::array<float, 2> Player::pointerPosition(POINT client) const {
  return {static_cast<float>(client.x) / static_cast<float>(renderer_.width()),
          static_cast<float>(client.y) / static_cast<float>(renderer_.height())};
}
void Player::registerTrayIcon() {
  if (tray_.cbSize && !Shell_NotifyIconW(NIM_ADD, &tray_) && !Shell_NotifyIconW(NIM_MODIFY, &tray_))
    diagnostics_.write("WARN", "tray-icon registration failed after add and modify");
}

void Player::claimExitShortcut(HWND window) {
  if (!options_.headless && !exitShortcut_ && !quittingSession_)
    exitShortcut_ = RegisterHotKey(window, ExitHotkey, MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, 'Q') != FALSE;
}
void Player::quitSession(HWND window, const char *source) {
  if (quittingSession_)
    return;
  quittingSession_ = true;
  diagnostics_.write("INFO", std::string("player-quit source=") + source);
  if (!presenter_.active()) {
    resetPluginPointer();
    displayGuard_.stop();
    keyboardTaskbar_.restore();
  }
  // The event also reaches a panel still creating its first UI window.
  const auto name = L"Local\\" + options_.rootEndpoint + L"-ManagerQuit";
  HANDLE panel = OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str());
  bool opening = false;
  if (panel) {
    opening = SetEvent(panel) != FALSE;
    CloseHandle(panel);
  }
  // A live panel drains pending settings, then sends the ordinary player stop.
  const bool notified = notifyManager(options_.rootEndpoint, QuitSessionMessage);
  if ((!notified && !opening) || !SetTimer(window, CloseTimer, 8000, nullptr))
    PostMessageW(window, WM_CLOSE, 0, 0);
}
HRESULT Player::submitWindow(IDXGISwapChain *chain, WindowPresenter::Diagnostic diagnostic) {
  if (stopAfterPresent_ || !afterPresent_.empty())
    return DXGI_ERROR_WAS_STILL_DRAWING;
  const auto result = presenter_.submit(chain, window_, {
      WM_CLOSE, WM_HOTKEY, QuitSessionMessage, WM_WTSSESSION_CHANGE, WM_DISPLAYCHANGE, WM_POWERBROADCAST,
      WM_DEVICECHANGE, DesktopWallpaperLayer::Lost, taskbarCreated_, CommandMessage}, diagnostic);
  if (presenter_.revoked())
    frame_.revoke();
  else if (presenter_.timedOut())
    refreshDisplayGuard();
  return result;
}

LRESULT Player::duringPresentation(HWND h, UINT m, WPARAM w, LPARAM l) {
  // A sent message can run inside PeekMessage even with a command filter.
  // Keep pointer-bearing payloads on the current stack. Only defer scalar
  // notifications whose handlers ignore lParam, one value per message.
  if (m == WindowPresenter::Timeout) {
    if (dispatching_)
      dispatching_->waitingForOutput.store(true);
    refreshDisplayGuard();
    return 0;
  }
  const bool quit = (m == WM_HOTKEY && w == ExitHotkey) || (m && m == QuitSessionMessage);
  const bool session = m == WM_WTSSESSION_CHANGE && (sessionNotifications_ || options_.headless) &&
      (w == WTS_SESSION_LOCK || (w == WTS_SESSION_UNLOCK && (lockDuringPresent_ || sessionLocked_)));
  const bool lost = m == DesktopWallpaperLayer::Lost && w && desktopLayer_.get() == reinterpret_cast<HWND>(w);
  const bool target = m == WM_DISPLAYCHANGE || (!options_.headless && m == WM_DEVICECHANGE && w == DBT_DEVNODES_CHANGED) ||
      (m == WM_POWERBROADCAST && w == PBT_APMRESUMEAUTOMATIC) ||
      session || lost;
  if (target || quit || m == WM_CLOSE || m == WM_DESTROY) {
    presenter_.revoke();
    frame_.revoke();
    lockDuringPresent_ |= m == WM_WTSSESSION_CHANGE && w == WTS_SESSION_LOCK;
    if (m != WM_DESTROY)
      withdrawDisplay();
    if (m == WM_DESTROY) {
      stopAfterPresent_ = true;
      server_.requestStop();
      PostQuitMessage(0);
    } else if (m == WM_CLOSE || quit) {
      if (quit)
        quitSession(h, m == WM_HOTKEY ? "hotkey" : "peer");
      stopAfterPresent_ = true;
      server_.requestStop();
    } else {
      afterPresent_[m] = w;
    }
    return m == WM_POWERBROADCAST ? TRUE : 0;
  }
  if (m == WM_SETTINGCHANGE || m == DesktopWallpaperLayer::Refresh || (taskbarCreated_ && m == taskbarCreated_)) {
    afterPresent_[m] = 0;
    return 0;
  }
  if (m == WM_NCHITTEST)
    return HTTRANSPARENT;
  return DefWindowProcW(h, m, w, l);
}

void Player::drainPresentation() {
  if (presenter_.active() || stopAfterPresent_)
    return;
  if (!afterPresent_.empty()) {
    auto events = std::exchange(afterPresent_, {});
    // Coalescing is safe only if a rapid lock/unlock cannot erase the
    // revocation, input reset and retirement of the old display.
    if (std::exchange(lockDuringPresent_, false))
      setSessionLocked(true);
    for (const auto &[id, value] : events) {
      if (!IsWindow(window_))
        return;
      message(window_, id, value, 0);
    }
  }
  if (std::exchange(pauseAfterPresent_, false))
    dispatch({{"action", "pause"}});
  if (std::exchange(hideAfterPresent_, false))
    dispatch({{"action", "hide"}});
}

LRESULT Player::message(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (presenter_.active() && m == CommandMessage && (!presenter_.unknown() || InSendMessage()))
    return 0;
  if (presenter_.active() && m != CommandMessage)
    return duringPresentation(h, m, w, l);
  if (m && m == ClaimShortcutMessage) {
    claimExitShortcut(h);
    return 0;
  }
  if ((m && m == QuitSessionMessage) || (m == WM_HOTKEY && w == ExitHotkey)) {
    quitSession(h, m == WM_HOTKEY ? "hotkey" : "peer");
    return 0;
  }
  if (taskbarCreated_ && m == taskbarCreated_) {
    registerTrayIcon();
    refreshDesktopLayer();
    refreshKeyboardTaskbar();
    return 0;
  }
  if (keyboard_)
    keyboard_->process(m, w, l);
  switch (m) {
  case PreviewMirror::Attach:
    if (!options_.headless)
      mirror_.attach(reinterpret_cast<HWND>(w), options_.rootEndpoint, packId_);
    return 0;
  case PreviewMirror::Gesture: {
    if (!preview_ || !options_.previewFollow || !preview_->ready || paused_ || !visible_)
      return 0;
    if (w == PreviewMirror::Reset) {
      stopEffects();
      return 0;
    }
    const auto usage = LOWORD(w);
    const auto fn = usage == 0 ? mapping_.fnKey() : std::nullopt;
    const auto *key = fn ? &*fn : mapping_.findUsage(usage);
    if (!key) return 0;
    const float x = LOWORD(l) / 65535.f, y = HIWORD(l) / 65535.f;
    if (HIWORD(w)) {
      ++mirror_.downs;
      trigger(x, y, key->code);
    } else {
      ++mirror_.ups;
      if (scene_.plugin) sendPluginEvent(A75_KEY_UP, x, y, key->code.c_str());
    }
    return 0;
  }
  case WM_WINDOWPOSCHANGING:
    // Older guards push foreign windows off the keyboard via SetWindowPos.
    // chooseMonitor updates outputBounds_ before moving to a new display.
    if (!options_.headless && !desktopActive_ && hasMonitor_ && !sessionLocked_ &&
        l && IsWindowVisible(h)) {
      auto &pos = *reinterpret_cast<WINDOWPOS *>(l);
      if (!(pos.flags & SWP_NOMOVE)) {
        pos.x = outputBounds_.left;
        pos.y = outputBounds_.top;
      }
    }
    break;
  case CommandMessage: {
    auto call = commands_.claim(w);
    if (!call)
      return 0;
    auto *prior = std::exchange(dispatching_, call.get());
    call->response = GetTickCount64() >= call->deadline ? CommandCall::expired()
                                                       : dispatch(call->request, &call->directSelection);
    dispatching_ = prior;
    // The headless first-key probe reports delivery, not queue admission.
    // Defer only this diagnostic reply; the window thread must keep pumping.
    if (options_.headless && selection_ && selection_->firstDown && !selection_->testKeyReply &&
        call->response.value("ok", false) && call->response.at("result").is_object() &&
        call->response.at("result").value("keyHandle", -1) > 0)
      call->testKeyReply = selection_->testKeyReply.emplace().get_future();
    if (call->response.value("ok", false) &&
        call->response.at("result").contains("pendingCatalogRevision"))
      call->legacyCatalogWait = catalogScan_;
    call->resumePreview();
    call->delivered.set_value();
    return 1;
  }
  case DesktopWallpaperLayer::Refresh:
    refreshDesktopLayer();
    return 0;
  case DesktopWallpaperLayer::Lost:
    if (desktopLayer_.get()==reinterpret_cast<HWND>(w)) {
      desktopLayer_.reset();
      refreshDesktopLayer();
    }
    return 0;
  case WM_WTSSESSION_CHANGE:
    if (sessionNotifications_ || (options_.headless && usesOutputWindow())) {
      if (w == WTS_SESSION_LOCK || w == WTS_SESSION_UNLOCK)
        setSessionLocked(w == WTS_SESSION_LOCK);
    }
    return 0;
  case WM_DISPLAYCHANGE:
    if (usesOutputWindow()) {
      invalidateMonitor("Display topology changed");
      chooseMonitor(true);
    }
    return 0;
  case WM_POWERBROADCAST:
    // Resume can finish without a display-change notification. Let Windows
    // rebuild the monitor paths before resolving the saved keyboard screen.
    if (w != PBT_APMRESUMEAUTOMATIC || !usesOutputWindow()) break;
    resetKeyboardCapture();
    invalidateMonitor("Windows resumed");
    updateVisibility();
    if (!resumeTopologyPending_) {
      resumeTopologyPending_ = SetTimer(h, MonitorTopologyTimer, 250, nullptr) != 0;
      if (resumeTopologyPending_) {
        diagnostics_.write("INFO", "power-resume topology-refresh=scheduled");
      } else {
        diagnostics_.write("WARN", "power-resume topology timer unavailable");
        chooseMonitor(true);
      }
    }
    return TRUE;
  case WM_DEVICECHANGE:
    if (!options_.headless && w == DBT_DEVNODES_CHANGED) {
      invalidateMonitor("Display devices may have changed");
      updateVisibility();
      if (!SetTimer(h, MonitorTopologyTimer, 250, nullptr))
        chooseMonitor(true);
    }
    break;
  case WM_SETTINGCHANGE:
    if (desktopActive_) PostMessageW(h,DesktopWallpaperLayer::Refresh,0,0);
    else if (keyboardZOrderTimer_)
      keepKeyboardAboveTaskbar(h);
    break;
  case WM_MOUSEACTIVATE:
    return MA_NOACTIVATE;
  case WM_NCHITTEST: {
    if (pluginPointerDown_)
      return HTCLIENT;
    if (pluginPointerEnabled()) {
      POINT client{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
      if (ScreenToClient(h, &client)) {
        const auto pos = pointerPosition(client);
        if (hitPlugin(pos[0], pos[1]))
          return HTCLIENT;
      }
    }
    return HTTRANSPARENT;
  }
  case WM_LBUTTONDOWN:
    if (pluginPointerEnabled()) {
      if (pluginPointerDown_)
        return 0;
      const auto pos = pointerPosition({GET_X_LPARAM(l), GET_Y_LPARAM(l)});
      pluginPointerDown_ = true;
      if (sendPluginEvent(A75_POINTER_DOWN, pos[0], pos[1])) {
        SetCapture(h);
        TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, h, 0};
        if (GetCapture() == h && TrackMouseEvent(&tracking))
          return 0;
      }
      resetPluginPointer();
      return 0;
    }
    break;
  case WM_MOUSEMOVE:
    if (pluginPointerEnabled()) {
      const auto pos = pointerPosition({GET_X_LPARAM(l), GET_Y_LPARAM(l)});
      if (pluginPointerDown_ && (!(w & MK_LBUTTON) || pos[0] < 0 || pos[0] >= 1 ||
                                 pos[1] < 0 || pos[1] >= 1)) {
        resetPluginPointer();
        return 0;
      }
      sendPluginEvent(A75_POINTER_MOVE, pos[0], pos[1]);
      return 0;
    }
    break;
  case WM_LBUTTONUP:
    if (pluginPointerDown_) {
      if (pluginPointerEnabled()) {
        const auto pos = pointerPosition({GET_X_LPARAM(l), GET_Y_LPARAM(l)});
        resetPluginPointer(false);
        sendPluginEvent(A75_POINTER_UP, pos[0], pos[1]);
      } else {
        resetPluginPointer();
      }
      return 0;
    }
    break;
  case WM_MOUSELEAVE:
  case WM_CAPTURECHANGED:
    resetPluginPointer();
    return 0;
  case WM_CANCELMODE:
    resetPluginPointer();
    break;
  case WM_ERASEBKGND:
    return 1;
  case WM_PAINT: {
    PAINTSTRUCT paint;
    const HDC dc = BeginPaint(h, &paint);
    if (basicFallbackReady()) {
      RECT client{};
      const bool painted = GetClientRect(h, &client) && basicFeedback_.paint(dc, client);
      EndPaint(h, &paint);
      if (!painted) {
        basicFeedback_.release();
        ShowWindow(h, SW_HIDE);
      }
      return 0;
    }
    EndPaint(h, &paint);
    if (basicFeedback_.ready()) {
      // A physical target may have disappeared before its topology message.
      basicFeedback_.release();
      if (!renderer_.hasRenderTarget())
        ShowWindow(h, SW_HIDE);
    }
    if (!paused_) frame_.request();
    return 0;
  }
  case WM_TIMER:
    if (w == MediaPollTimer) {
      if (!options_.headless && !sessionNotifications_)
        setSessionLocked(observeSessionLock());
      // A legacy installation may start after we acquired the cooperative lock.
      if (!options_.headless && hasMonitor_ && !sessionLocked_ &&
          displayClaims_.legacyConflict(outputBounds_))
        chooseMonitor(true);
      if (!liveFrames_.active(packId_) || !canMirrorFrames()) liveFrames_.close();
      else {
        liveFrames_.poll();
        liveFrames_.releaseIdleReadback(GetTickCount64());
      }
      if (desktopActive_ && hasMonitor_ && !sessionLocked_ &&
          (desktopRecovery_.waiting() ? (shouldShowDesktop() && desktopRecovery_.due()) :
                            desktopLayer_.refreshReason(outputBounds_, shouldShowDesktop()) != nullptr))
        refreshDesktopLayer("timer");
      if (desktopRecovery_.confirming() && desktopRecovery_.confirm(desktopLayer_.get(),
              shouldShowDesktop() && desktopError_.empty() && !desktopLayer_.surfaceProblem(outputBounds_))) {
        lastDesktopDiagnostic_.clear();
        diagnostics_.write("INFO", "desktop-layer resumed" + desktopContext() + desktopLayer_.describe());
      }
      // An idle scene may have been occluded when its surface was restored.
      if (desktopRecovery_.needsFrame() && shouldShowDesktop())
        frame_.request();
      syncMedia();
      return 0;
    }
    if (w == MediaVideoTimer) { drawMedia(); return 0; }
    if (w == PreviewReaderTimer && preview_ && !preview_->connected()) {
      DestroyWindow(h);
      return 0;
    }
    if (w == CloseTimer) {
      KillTimer(h, CloseTimer);
      DestroyWindow(h);
    }
    if (w == KeyboardZOrderTimer)
      keepKeyboardAboveTaskbar(h);
    if (w == MonitorTopologyTimer) {
      KillTimer(h, MonitorTopologyTimer);
      chooseMonitor(true);
      if (std::exchange(resumeTopologyPending_, false))
        diagnostics_.write("INFO", "power-resume topology-refreshed connected=" +
            std::to_string(hasMonitor_) + " output=" + desktopRect(outputBounds_));
    }
    return 0;
  case WM_CLOSE:
    DestroyWindow(h);
    return 0;
  case WM_DESTROY:
    if (sessionNotifications_)
      WTSUnRegisterSessionNotification(h);
    desktopLayer_.reset();
    if (exitShortcut_) {
      UnregisterHotKey(h, ExitHotkey);
      exitShortcut_ = false;
      if (!quittingSession_) notifyManager(options_.rootEndpoint, ClaimShortcutMessage);
    }
    if (preview_) mirror_.detach(h);
    RemovePropW(h, (options_.rootEndpoint + L"-PlayerWindow").c_str());
    resetPluginPointer();
    displayGuard_.stop();
    keyboardTaskbar_.restore();
    server_.requestStop();
    PostQuitMessage(0);
    return 0;
  case WM_NCDESTROY:
    RemovePropW(h, DisplayClaims::ProtocolProperty);
    RemovePropW(h, L"NonRudeHWND");
    break;
  case WM_MEASUREITEM:
    if (activeTrayMenu_ && l && activeTrayMenu_->measure(*reinterpret_cast<MEASUREITEMSTRUCT *>(l)))
      return TRUE;
    break;
  case WM_DRAWITEM:
    if (activeTrayMenu_ && l && activeTrayMenu_->draw(*reinterpret_cast<const DRAWITEMSTRUCT *>(l)))
      return TRUE;
    break;
  case TrayMessage:
    if (l == WM_LBUTTONDBLCLK) {
      openManager();
      return 0;
    }
    if (l == WM_RBUTTONUP) {
      if (activeTrayMenu_) return 0;
      POINT point{};
      if (!GetCursorPos(&point)) return 0;
      std::optional<bool> graphite;
      bool english = false;
      try {
        const auto settings = readJson(options_.root / L"data/app-settings.json");
        english = settings.value("language", std::string{}) == "en-US";
        const auto theme = settings.value("theme", std::string{});
        if (theme == "graphite" || theme == "paper") graphite = theme == "graphite";
      } catch (const std::exception &) {
        // An unconfigured manager leaves the tray on the system theme.
      }
      TrayMenu appearance(point, graphite);
      const HMENU menu = appearance.root();
      if (!menu) return 0;
      appearance.append(menu, 1, english ? L"Open manager" : L"打开控制台");
      const bool resumeInteraction = temporaryPauseOwner_ ? persistedPaused_ : paused_;
      appearance.append(menu, 2, english ? (resumeInteraction ? L"Resume interaction" : L"Pause interaction")
                                         : (resumeInteraction ? L"恢复互动" : L"暂停互动"));
      appearance.append(menu, 3, english ? (visible_ ? L"Hide wallpaper" : L"Show wallpaper")
                                         : (visible_ ? L"隐藏壁纸" : L"显示壁纸"));
      std::vector<std::string> packChoices;
      const HMENU themes = appearance.createPopup();
      if (themes) {
        for (const auto &p : packs_) {
          if (!p.supported || packChoices.size() >= 20)
            continue;
          const UINT id = static_cast<UINT>(100 + packChoices.size());
          if (appearance.append(themes, id, wide(english ? englishWallpaperTitle(p.id, p.name, p.nameEn) : p.name), p.id == packId_))
            packChoices.push_back(p.id);
        }
        if (packChoices.empty() ||
            !appearance.append(menu, 0, english ? L"Wallpapers" : L"互动壁纸", false, themes))
          DestroyMenu(themes);
      }
      HKEY runKey = nullptr;
      bool autostart = false;
      if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0,
                        KEY_QUERY_VALUE, &runKey) == ERROR_SUCCESS) {
        autostart = RegQueryValueExW(runKey, L"ACTION75", nullptr, nullptr, nullptr, nullptr) ==
                    ERROR_SUCCESS;
        RegCloseKey(runKey);
      }
      appearance.append(menu, 24, english ? L"Start with Windows" : L"开机运行", autostart);
      appearance.append(menu, 25, english ? L"Diagnostics" : L"诊断");
      AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
      appearance.append(menu, 4, english ? L"Exit" : L"完全退出");
      activeTrayMenu_ = &appearance;
      const auto customChoice = appearance.show(h, point);
      UINT choice = 0;
      if (customChoice) {
        choice = *customChoice;
      } else {
        SetForegroundWindow(h);
        if (const auto popup = appearance.popupAnchor()) {
          choice = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_BOTTOMALIGN | TPM_RIGHTALIGN,
                                  popup->x, popup->y, 0, h, nullptr);
        } else {
          choice = TrackPopupMenu(menu, TPM_RETURNCMD, point.x, point.y, 0, h, nullptr);
        }
      }
      activeTrayMenu_ = nullptr;
      diagnostics_.write("INFO", std::string("Action75 tray popup closed mode=") +
          (customChoice ? "custom" : "system") + " command=" + std::to_string(choice));
      if (choice == 1)
        openManager();
      else if (choice == 2)
        dispatch({{"action", resumeInteraction ? "resume" : "pause"}});
      else if (choice == 3)
        dispatch({{"action", visible_ ? "hide" : "show"}});
      else if (choice == 4)
        quitSession(h, "tray");
      else if (choice == 24)
        openManager(L"--toggle-startup");
      else if (choice == 25)
        openManager(L"--diagnostics");
      else if (choice >= 100 && choice - 100 < packChoices.size()) {
        const auto reply = dispatch({{"action", "selectPack"}, {"id", packChoices[choice - 100]}});
        if (!reply.value("ok", false))
          error_ = reply.value("error", std::string("Wallpaper could not be selected"));
      }
      PostMessageW(h, WM_NULL, 0, 0);
      return 0;
    }
    break;
  }
  return DefWindowProcW(h, m, w, l);
}
bool Player::hasMotion() const {
  if (scene_.plugin.pending())
    return true;
  return visible_ && (outputReady() || offscreenOnly()) &&
         (renderer_.presentPending() || renderer_.isAnimated() ||
          (!paused_ && scene_.plugin && scene_.plugin.delay >= 0));
}

void Player::scheduleDeviceRecovery(const std::string &error) {
  liveFrames_.invalidate();
  if (deviceRetryAt_ || monitorSuspendAt_ || (graphicsSuspended_ && !hasMonitor_))
    return;
  deviceRetryAt_ = FramePacer::Clock::now();
  error_ = error.empty() ? "Graphics device was lost" : error;
  deviceRecoveryError_ = error_;
  auto loss = scene_.plugin ? scene_.plugin->deviceRemoval() : DeviceRemoval{};
  if (!loss) {
    const auto *dx12 = renderer_.dx12();
    const auto reason = dx12 && dx12->device() ? dx12->device()->GetDeviceRemovedReason() :
        renderer_.device() ? renderer_.device()->GetDeviceRemovedReason() : S_OK;
    loss = DeviceRemoval::host(dx12 ? DeviceRemoval::Source::Host12 : DeviceRemoval::Source::Host11,
                               renderer_.adapterLuid(), reason);
  }
  diagnostics_.write("WARN", "graphics-recovery pack=" + packId_ + " " + loss.diagnostic() + " error=" + error_);
}

void Player::releaseGraphics() {
  cancelSelection("Graphics output was released");
  dx12PresentCounters_.discardPending();
  resetPluginPointer(false);
  retireSettingsTicket("Graphics output was released");
  scene_ = {};
  // Output lifetime is independent of an interrupted wallpaper recovery.
  // Explicit deselection and successful activation clear that intent.
  perf_.reset();
  clearMedia();
  renderer_.releaseResources();
  desktopLayer_.reset();
  desktopActive_=false;
  desktopRecovery_.reset();
}

void Player::suspendGraphics() {
  monitorSuspendAt_.reset();
  deviceRetryAt_.reset();
  graphicsSuspended_ = true;
  releaseGraphics();
  pacer_.reset();
  diagnostics_.write("INFO", "Graphics released while the keyboard display is disconnected");
}

void Player::recoverGraphics() {
  std::string error;
  bool restored = false;
  try {
    restored = restoreDevice(error);
  } catch (const std::exception &failure) {
    error = failure.what();
  }
  if (restored) {
    deviceRetrySeconds_ = 1;
    deviceRetryAt_.reset();
    ignoreSwapWait_ = false;
    swapWait_.ready();
    if (reconnectPending_) {
      startReconnect();
      return;
    }
    deviceRecoveryError_.clear();
    diagnostics_.write(error.empty() ? "INFO" : "WARN",
                       error.empty() ? "Graphics device restored" : error);
  } else {
    if (graphicsSuspended_)
      releaseGraphics();
    deviceRetryAt_ = FramePacer::Clock::now() + std::chrono::seconds(deviceRetrySeconds_);
    deviceRetrySeconds_ = (std::min)(deviceRetrySeconds_ * 2, 8u);
    deviceRecoveryError_ = error;
    if (error != error_)
      diagnostics_.write("WARN", error);
    if (!renderer_.hasRenderTarget())
      updateVisibility();
  }
  error_ = std::move(error);
}

void Player::startReconnect() {
  if (!reconnectPending_ || selection_ || firstSubmission_ || graphicsSuspended_ || sessionLocked_ ||
      (!hasMonitor_ && !offscreenOnly()) || monitorSuspendAt_ || deviceRetryAt_ || outputRetryAt_)
    return;
  try {
    const auto *pack = selectedPack();
    if (pack && activeProfile_ && pack->nativeModule == activeNativeModule_ &&
        pack->usesD3D12 == activeNativeUsesD3D12_) {
      if (resumeCandidate(*pack, SelectionPurpose::Reconnect, error_, activeImport()))
        return;
    } else {
      error_ = "The active wallpaper is no longer available for reconnect";
    }
  } catch (const std::exception &failure) {
    error_ = failure.what();
  }
  reconnectPending_ = false;
  pluginRecoveryPending_ = true;
  diagnostics_.write("WARN", error_);
}

bool Player::restoreDevice(std::string &error) {
  if (packId_.empty())
    return true;
  const bool reconnecting = graphicsSuspended_;
  unsigned width = renderer_.width(), height = renderer_.height();
  RECT client{};
  if (usesOutputWindow() && GetClientRect(window_, &client) &&
      client.right > client.left && client.bottom > client.top) {
    width = static_cast<unsigned>(client.right - client.left);
    height = static_cast<unsigned>(client.bottom - client.top);
  }
  if (!width || !height) {
    width = preview_ ? PreviewStream::Width : 1920;
    height = preview_ ? PreviewStream::Height : 720;
  }

  releaseGraphics();

  std::error_code fileError;
  const bool missingModule = !activeNativeModule_.empty() &&
                             !fs::is_regular_file(activeNativeModule_, fileError);
  auto *selected = selectedPack();
  if (!selected && !activeNativeModule_.empty() && !missingModule) {
    refreshPacks();
    selected = selectedPack();
  }
  const bool use12 = selected ? selected->usesD3D12 : activeNativeUsesD3D12_;
  if (selected && !missingModule && activeProfile_ &&
      !options_.importTrial && selected->kind == "native") {
    // The old output has been released. Build both the output and its first
    // frame off-thread, retaining the live profile and immutable import.
    graphicsSuspended_ = false;
    reconnectPending_ = true;
    updateVisibility();
    return true;
  }
  reconnectPending_ = false;
  if (!initializeOutput(use12, width, height, false, error))
    return false;
  if (!reconnecting)
    chooseMonitor();
  if (!renderer_.hasRenderTarget()) {
    error = error_.empty() ? "Graphics output could not be restored" : error_;
    return false;
  }

  if (!packId_.empty()) {
    const Pack *active = selectedPack();
    if (missingModule)
      error = "The active wallpaper DLL is unavailable";
    else if (!active)
      error = "The active wallpaper is no longer available";
    if (!active || missingModule || !activatePack(active, error, true)) {
      if (gpuDeviceLost())
        return false;
      if (missingModule && (preservedPackId_.empty() || preservedPackId_ == packId_))
        missingWallpaper_ = MissingWallpaper{activeNativeModule_,
                                            FramePacer::Clock::now() + std::chrono::seconds(1)};
      // Recover a previous wallpaper or release graphics while retrying a missing DLL.
      graphicsSuspended_ = false;
      deviceRetryAt_.reset();
      fallBackAfterWallpaperFailure();
      if (!selection_ && !packId_.empty() && (!renderer_.hasRenderTarget() || gpuDeviceLost()))
        return false;
    }
  }
  pacer_.reset();
  if (reconnecting) {
    graphicsSuspended_ = false;
    updateVisibility();
  }
  return true;
}

void Player::render() {
  const bool phaseReset = frame_.needed();
  const auto deliver = [this](uint32_t type, float x, float y, const char *code) {
    return deliverPluginEvent(type, x, y, code, "{}", !options_.importTrial);
  };
  const auto now = FramePacer::Clock::now();
  const auto sceneTime = scene_.timeline.at(clockSeconds(now));
  const auto complete = [this](uint32_t type) { return completePluginEvent(type); };
  const auto finish = [this, sceneTime] { return scene_.finishPendingFrame(renderer_, sceneTime, error_); };
  const auto tick = scene_.plugin.beforeDraw(error_, frame_.canSubmit(), finish, deliver, complete);
  if (tick == SceneWorker::Tick::CallbacksOnly || tick == SceneWorker::Tick::Failed) {
    if (tick == SceneWorker::Tick::Failed)
      pluginFailed();
    pacer_.servicedPendingWork(FramePacer::Clock::now(), scene_.plugin.pending());
    if (!frame_.needed() && !hasMotion())
      pacer_.reset();
    return;
  }
  const auto *output12 = renderer_.dx12();
  const bool countDraw = options_.dx12PresentStats && output12 && output12->hasWindowPresentation() && scene_.plugin;
  const bool idleDraw = countDraw && !phaseReset && scene_.plugin.delay < 0;
  if (countDraw && tick == SceneWorker::Tick::StartFrame)
    ++dx12PresentCounters_.drawCalls;
  auto begin = now;
  if (perf_)
    perf_->begin(renderer_.context());
  const bool streamFrame = liveFrames_.active(packId_) && canMirrorFrames();
  if (tick == SceneWorker::Tick::StartFrame) {
    // ContinueFrame still has an active FrameCommit. Its needed() flag
    // does not mean a fresh invalidation, and the wait used this frame's budget.
    pacer_.startFrame(now, phaseReset);
    const bool capture = streamFrame && liveFrames_.beginFrame();
    if (output12 && scene_.plugin) {
      scene_.plugin->requestPreview(streamFrame, capture);
      if (capture) liveFrames_.requested();
    }
  }
  if (tick == SceneWorker::Tick::StartFrame)
    frame_.begin();
  bool drew = scene_.draw(renderer_, sceneTime, error_, !options_.importTrial);
  if (scene_.plugin && !drew) {
    if (perf_)
      perf_->end(renderer_.context(), std::chrono::duration<float, std::milli>(FramePacer::Clock::now() - begin).count());
    pluginFailed();
    return;
  }
  if (drew && scene_.plugin.framePending()) {
    // There is no new frame yet. Keep the last presented surface visible
    // and let the main loop handle IPC, input, display changes and shutdown.
    if (perf_)
      perf_->end(renderer_.context(),
                 std::chrono::duration<float, std::milli>(FramePacer::Clock::now() - begin).count());
    pacer_.servicedPendingWork(FramePacer::Clock::now(), true);
    return;
  }
  const auto backgroundError = renderer_.backgroundError();
  if (drew && !backgroundError.empty())
    error_ = backgroundError;
  // A busy or occluded target is non-fatal, but has not accepted the frame.
  const bool attempted = drew && frame_.canSubmit();
  // Repeat at the output boundary. A different immutable revision may have
  // been published while the window was occluded or the GPU was busy.
  if (attempted && firstSubmission_ && !submissionCurrent(error_)) {
    if (perf_)
      perf_->end(renderer_.context(), std::chrono::duration<float, std::milli>(FramePacer::Clock::now() - begin).count());
    settleFirstSubmission("failed", error_);
    return;
  }
  if (attempted && streamFrame && !output12)
    liveFrames_.copy(renderer_.context(), renderer_.outputTexture(), !hasMotion());
  const bool diagnostic = attempted && firstSubmission_ && !testPresentPack_.empty() && testPresentPack_ == packId_;
  const bool inject = diagnostic && !testPresentDelay_.delayMs;
  if (inject && testPresentResult_ == E_FAIL) {
    testPresentPack_.clear();
    error_ = "Diagnostic present failed (-2147467259)";
  }
  const bool healthy = attempted && (inject ? testPresentResult_ != E_FAIL :
      renderer_.present(error_, [this, diagnostic](auto *chain) {
        if (diagnostic)
          testPresentPack_.clear();
        return submitWindow(chain, diagnostic ? std::exchange(testPresentDelay_, {}) : WindowPresenter::Diagnostic{});
      }));
  const auto hr = inject ? testPresentResult_ : renderer_.lastPresentResult();
  const bool testOcclusion = !inject && options_.headless && options_.testWindow != TestWindow::None &&
                             hr == DXGI_STATUS_OCCLUDED;
  using Result = FrameCommit::Result;
  const auto outcome = !healthy ? Result::Failed
                     : hr == S_OK || testOcclusion ? Result::Accepted
                     : hr == DXGI_ERROR_WAS_STILL_DRAWING ? Result::Busy : Result::Occluded;
  const bool submitted = frame_.complete(outcome);
  if (attempted && outcome == Result::Occluded)
    pacer_.occluded(FramePacer::Clock::now());
  if (streamFrame) {
    bool delayed = false;
    const auto *pixels = output12 && scene_.plugin ? scene_.plugin->previewFrame(delayed) : nullptr;
    liveFrames_.complete(submitted ? hr : E_FAIL,
                         framesRendered_ + 1, pixels, delayed);
  }
  if (countDraw && attempted)
    dx12PresentCounters_.recordPresent(hr, true, idleDraw);
  frameMs_ =
      std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - begin).count();
  if (perf_)
    perf_->end(renderer_.context(), frameMs_);
  if (stopAfterPresent_ || (presenter_.revoked() && !afterPresent_.empty()))
    return;
  if (firstSubmission_ && !submitted && (gpuDeviceLost() || (attempted && !healthy))) {
    settleFirstSubmission("failed", error_.empty() ? "Wallpaper output failed before submission" : error_);
    return;
  }
  if (!submitted && gpuDeviceLost()) {
    scheduleDeviceRecovery(error_);
  } else if (attempted && !healthy) {
    paused_ = true;
    updateVisibility();
  }
  if (submitted) {
    ++framesRendered_;
    if (perf_)
      perf_->submitted();
    if (!options_.headless && visible_ && outputReady() && renderer_.hasWindowPresentation() &&
        IsWindowVisible(desktopActive_ ? desktopLayer_.get() : window_))
      scene_.hasSubmission = true;
    if (desktopRecovery_.confirming()) {
      const auto result = renderer_.lastPresentResult();
      // Isolated window tests run on a non-interactive desktop. DXGI always
      // reports it as occluded, even with a correctly positioned test window.
      const bool testFrame = options_.testWindow != TestWindow::None && result == DXGI_STATUS_OCCLUDED;
      if ((result == DXGI_STATUS_OCCLUDED && !testFrame) || !shouldShowDesktop())
        desktopRecovery_.invalidateFrame();
      else if ((result == S_OK || testFrame) && desktopRecovery_.needsFrame() &&
               !desktopLayer_.surfaceProblem(outputBounds_))
        desktopRecovery_.presented(desktopLayer_.get());
    }
    if (visible_ && outputReady() && !desktopRecovery_.waiting()) {
      const auto result = renderer_.lastPresentResult();
      const bool testFrame = options_.headless && options_.testWindow != TestWindow::None &&
                             result == DXGI_STATUS_OCCLUDED;
      const bool targetVisible = !usesOutputWindow() ||
          (renderer_.hasWindowPresentation() &&
           (desktopActive_ ? !desktopLayer_.surfaceProblem(outputBounds_) &&
                                 IsWindowVisible(desktopLayer_.get())
                           : IsWindowVisible(window_) != FALSE));
      if ((result == S_OK || testFrame) && targetVisible) {
        if (lastConfirmedPack_ != packId_)
          lastConfirmedPack_ = packId_;
        lastConfirmedAt_ = GetTickCount64();
        confirmImportedPlayback();
        if (firstSubmission_)
          settleFirstSubmission("ready");
      }
    }
    CompositedFrame composite{renderer_,mediaReady_?mediaLayer_.get():nullptr};
    if (preview_ && !preview_->send(composite, error_))
      PostQuitMessage(0);
    if (diagnosticTriggerTicks_.QuadPart && !diagnosticFrameNumber_) {
      QueryPerformanceCounter(&diagnosticFrameTicks_);
      diagnosticFrameNumber_ = framesRendered_;
    }
  }
  if (healthy)
    scene_.plugin.afterPresent(deliver);
  pacer_.servicedPendingWork(FramePacer::Clock::now(), scene_.plugin.pending());
  pacer_.finishFrame(renderFps(), preview_ || frame_.needed() || hasMotion());
}

static void checkImportImages(const fs::path &directory, const fs::path &coverToDecode,
                              const fs::path &mediaImage) {
  Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(factory.GetAddressOf()))))
    throw std::runtime_error("无法初始化图片检查");
  std::uint64_t pixels = 0;
  for (const auto &entry : fs::recursive_directory_iterator(directory)) {
    if (!entry.is_regular_file())
      continue;
    auto extension = entry.path().extension().wstring();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](wchar_t c) { return std::towlower(c); });
    const bool source = !mediaImage.empty() && fs::equivalent(entry.path(), mediaImage);
    const GUID *expected=nullptr;
    if (extension==L".png") expected=&GUID_ContainerFormatPng;
    else if (extension==L".jpg" || extension==L".jpeg") expected=&GUID_ContainerFormatJpeg;
    else if (source && extension==L".bmp") expected=&GUID_ContainerFormatBmp;
    else if (source && (extension==L".tif" || extension==L".tiff")) expected=&GUID_ContainerFormatTiff;
    else if (source && extension==L".webp") expected=&GUID_ContainerFormatWebp;
    else continue;
    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    UINT width = 0, height = 0;
    const auto name = entry.path().lexically_relative(directory).u8string();
    if (FAILED(factory->CreateDecoderFromFilename(entry.path().c_str(), nullptr, GENERIC_READ,
                                                  WICDecodeMetadataCacheOnLoad, &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&width, &height)))
      throw std::runtime_error("无法解码图片：" + name);
    GUID format{};
    if (FAILED(decoder->GetContainerFormat(&format)) || !IsEqualGUID(format,*expected))
      throw std::runtime_error("图片内容与扩展名不符：" + name);
    const auto area=std::uint64_t(width)*height;
    if (!source) pixels+=area;
    const unsigned sideLimit=source ? 16384 : 4096;
    if (!width || !height || width>sideLimit || height>sideLimit ||
        (source ? area>33554432u : pixels>16*1024*1024u))
      throw std::runtime_error("图片尺寸或像素总量超出导入上限：" + name);
    if (!coverToDecode.empty() && fs::equivalent(entry.path(), coverToDecode)) {
      // Decode the cover without allocating a graphics device inside the trial job.
      Microsoft::WRL::ComPtr<IWICFormatConverter> rgba;
      if (FAILED(factory->CreateFormatConverter(&rgba)) ||
          FAILED(rgba->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA,
                                  WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
        throw std::runtime_error("Cannot decode wallpaper cover");
      std::vector<BYTE> strip(width * 4 * std::min(height, 32u));
      for (UINT y = 0; y < height; y += 32) {
        WICRect bounds{0, INT(y), INT(width), INT(std::min(32u, height - y))};
        if (FAILED(rgba->CopyPixels(&bounds, width * 4, UINT(strip.size()), strip.data())))
          throw std::runtime_error("Cannot decode wallpaper cover pixels");
      }
    }
  }
}

json Player::trialWallpaper() {
  refreshPacks();
  if (packs_.size() != 1 || !packs_.front().supported)
    throw std::runtime_error("清单的后端参数不符合要求，请检查图集格数、播放时长或效果大小");
  const auto &pack = packs_.front();
  if (!pack.importTrialAllowed)
    throw std::runtime_error("该壁纸类型不支持导入试播");
  // A direct --import-trial also crosses the executable policy seam.
  if (pack.kind == "native" && !launchAllowed(launchForPack(pack, options_), error_))
    throw std::runtime_error(error_);
  const auto manifest = readJson(pack.directory / L"manifest.json");
  const auto preview = manifest.contains("preview")
                           ? packAsset(pack.directory, manifest.at("preview").get<std::string>())
                           : pack.directory / L"preview.png";
  const bool hasCover = fs::is_regular_file(preview);
  checkImportImages(pack.directory, pack.usesD3D12 && hasCover ? preview : fs::path{},
                    pack.kind == "image" ? pack.background : fs::path{});
  gpuPreference_ = options_.integratedTrial ? GpuPreference::Integrated : GpuPreference::Discrete;
  if (!initializeOutput(pack.usesD3D12, 1920, 720, pack.kind == "video", error_))
    throw std::runtime_error(error_);
  if (!pack.usesD3D12 && hasCover && !renderer_.loadBackground(preview, error_))
    throw std::runtime_error(error_);
  if (!selectPack(pack.id, error_))
    throw std::runtime_error(error_);
  const auto handle = trigger(0.5f, 0.5f, scene_.plugin ? "Space" : "");
  const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(8);
  const auto trialFrame=options_.root / L"trial-frame.png";
  const bool video = pack.kind == "video";
  const int trialFrames = pack.kind == "image" || video ? 1 : 6;
  const bool dataVideoReady = video && scene_.plugin && std::string_view(scene_.plugin->executionMode())=="data-ordinary";
  // Dedicated data worker validates its actual video texture before selection.
  for (int frame = 0; frame < trialFrames || (video && !dataVideoReady && !renderer_.background()); ++frame) {
    if (video && FramePacer::Clock::now() >= deadline)
      throw std::runtime_error("无法解码视频首帧，请检查视频编码或安装对应的 Windows 解码器。");
    Sleep(16);
    if (frame == 3 && scene_.plugin && !sendPluginEvent(A75_KEY_UP, 0.5f, 0.5f, "Space"))
      throw std::runtime_error(error_);
    render();
    if (!error_.empty())
      throw std::runtime_error(error_);
  }
  // Both output paths wait for GPU completion before encoding the trial PNG.
  if (!renderer_.saveFrame(trialFrame, error_))
    throw std::runtime_error(error_);
  json report = {{"ok", true}, {"framesRendered", framesRendered_}, {"triggered", handle >= 0},
                 {"playerPid", GetCurrentProcessId()}, {"renderer", renderer_.dx12() ? "D3D12" : "D3D11"},
                 {"gpuAdapter", utf8(renderer_.adapterName())},
                 {"hostD3D11Device", renderer_.device() != nullptr},
                 {"hostD3D12Device", renderer_.dx12() && (renderer_.dx12()->device() ||
            (scene_.plugin && scene_.plugin->compositionOutput()))},
                 {"nativeWorkerPid", scene_.plugin ? scene_.plugin->workerPid() : 0}, {"dataRendererPid", scene_.plugin && std::string_view(scene_.plugin->executionMode())=="data-ordinary" ? scene_.plugin->workerPid() : 0}, {"dataExecutionMode", scene_.plugin && std::string_view(scene_.plugin->executionMode())=="data-ordinary" ? "ordinary" : "none"},
      {"nativeExecutionMode", scene_.plugin ? scene_.plugin->executionMode() : "none"},
        {"nativeBuiltinDeviceReused", scene_.plugin && scene_.plugin->builtinDeviceReused()},
                 {"nativeWorkerAbi", scene_.plugin ? scene_.plugin->renderAbi() : 0}};
  return report;
}

int Player::run() {
  if (!preview_)
    diagnostics_.initialize(options_.root);
  diagnostics_.write("INFO", "Player version " ACTION75_PLAYER_VERSION);
#ifdef ACTION75_WORKER_HANG_DIAGNOSTICS
  diagnostics_.write("INFO", "Wallpaper worker timeout capture enabled (worker hang diagnostics)");
#endif
  refreshPacks();
  const auto file = options_.stateDir / L"native-player.json";
  if (!preview_ && fs::exists(file)) {
    try {
      const auto stored = readJson(file);
      if (!stored.is_object())
        throw std::runtime_error("Player settings must be an object");
      const auto text = [&](const char *key, size_t limit = 1024) -> const std::string * {
        const auto it = stored.find(key);
        if (it == stored.end() || !it->is_string())
          return nullptr;
        const auto &value = it->get_ref<const std::string &>();
        return value.size() <= limit && value.find('\0') == std::string::npos ? &value : nullptr;
      };
      // The three fields form one binding. Dropping a damaged serial would
      // allow a different screen on the old port to inherit the wallpaper.
      const auto *device = text("monitorDevice");
      const auto *path = text("monitorTargetPath");
      const auto *serial = text("monitorTargetSerial", 128);
      if (device && !device->empty() && path && !path->empty() && serial) {
        storedMonitorDevice_ = *device;
        monitorIdentity_ = {wide(*path), wide(*serial)};
      }
      if (const auto *group = text("deviceGroup"))
        mapping_.deviceGroup = *group;
      if (const auto *pack = text("packId"); pack && PackSettingsStore::validPackId(*pack))
        packId_ = *pack;
      const auto flag = [&](const char *key, bool fallback = false) {
        const auto it = stored.find(key);
        return it != stored.end() && it->is_boolean() ? it->get<bool>() : fallback;
      };
      paused_ = flag("paused");
      visible_ = flag("visible", true);
      gamePreference_.load(flag("gameInputEnabled"));
      exclusiveDisplay_ = flag("exclusiveDisplay");
      hideKeyboardTaskbar_ = flag("hideKeyboardTaskbar");
      legacyPackId_ = packId_;
      for (const char *field :
           {"effectBrightness", "effectScale", "effectIntensity", "effectSaturation", "effectColor",
            "effectPalette", "effectPaletteColors", "effectHue"})
        if (stored.contains(field))
          legacyAppearance_[field] = stored[field];
    } catch (const std::exception &e) {
      fps_ = 60;
      storedMonitorDevice_.clear();
      monitorIdentity_ = {};
      packId_.clear();
      legacyPackId_.clear();
      legacyAppearance_ = json::object();
      mapping_.deviceGroup = "VID_1CA6&PID_1A0B";
      paused_ = false;
      visible_ = true;
      gamePreference_.load(false);
      exclusiveDisplay_ = false;
      hideKeyboardTaskbar_ = false;
      error_ = std::string("Settings could not be loaded; defaults are active: ") + e.what();
    }
  } else if (!options_.headless) {
    const auto first =
        std::find_if(packs_.begin(), packs_.end(), [](const Pack &pack) { return pack.supported; });
    if (first != packs_.end())
      packId_ = first->id;
  }
  persistedPaused_ = paused_;
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpfnWndProc = procedure;
  wc.lpszClassName = L"Action75NativeWindow";
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  RegisterClassExW(&wc);
  if (preview_) {
    window_ = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0,
                              HWND_MESSAGE, nullptr, wc.hInstance, this);
    if (!window_ || !SetTimer(window_, PreviewReaderTimer, 1000, nullptr))
      throw std::runtime_error("Cannot create preview message endpoint");
  } else
    window_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_TOPMOST,
                            wc.lpszClassName, L"Action75 Wallpaper", WS_POPUP, 0, 0,
                            1920, 720,
                            nullptr, nullptr, wc.hInstance, this);
  if (!window_)
    throw std::runtime_error("Cannot create native output window");
  SetPropW(window_, DisplayClaims::ProtocolProperty, ULongToHandle(1));
  if (!options_.importTrial) SetTimer(window_,MediaPollTimer,500,nullptr);
  // The keyboard output fills its monitor without entering Explorer's full-screen mode.
  if (!options_.headless) {
    SetPropW(window_, L"NonRudeHWND", reinterpret_cast<HANDLE>(TRUE));
    sessionLocked_ = observeSessionLock();
    if (!sessionNotifications_)
      diagnostics_.write("WARN", "Session state unavailable; keeping output hidden until retry");
  }
  gpuPreference_ = requestedGpu(options_.root);
  const std::string requested = std::move(packId_);
  packId_.clear();
  chooseMonitor();
  if (!requested.empty()) {
    // Start control, keyboard and tray before dispatching the saved intent.
    // Keep the existing preference until a replacement actually succeeds.
    preservedPackId_ = requested;
    startupWallpaper_ = requested;
  }
  if (!options_.headless) {
    keyboard_ = std::make_unique<RawKeyboard>(mapping_, [this](const KeyEvent &event) {
      physicalKey(InputRoute::Source::Local, event);
    });
    if (!keyboard_->attach(window_))
      throw std::runtime_error(keyboard_->lastError());
    icon_ = static_cast<HICON>(LoadImageW(nullptr, (options_.root / L"assets/app.ico").c_str(),
                                          IMAGE_ICON, 0, 0, LR_LOADFROMFILE | LR_DEFAULTSIZE));
    tray_.cbSize = sizeof(tray_);
    tray_.hWnd = window_;
    tray_.uID = 1;
    tray_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    tray_.uCallbackMessage = TrayMessage;
    tray_.hIcon = icon_ ? icon_ : LoadIcon(nullptr, IDI_APPLICATION);
    wcscpy_s(tray_.szTip, L"Action75 Wallpaper");
    taskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");
    if (taskbarCreated_)
      ChangeWindowMessageFilterEx(window_, taskbarCreated_, MSGFLT_ALLOW, nullptr);
    registerTrayIcon();
  }
  if (!preview_)
    SetPropW(window_, (options_.rootEndpoint + L"-PlayerWindow").c_str(), reinterpret_cast<HANDLE>(1));
  claimExitShortcut(window_);
  if (!server_.start(options_.pipe, [this](const json &request, ULONGLONG deadline) {
        const auto budget = [deadline](ULONGLONG limit) {
          const auto now = GetTickCount64();
          return std::chrono::milliseconds(now < deadline ? (std::min)(deadline - now, limit) : 0);
        };
        const auto onPlayerThread = [this, deadline, budget](const json &query, CatalogScan *wait = nullptr) {
          if (GetTickCount64() >= deadline)
            return CommandCall::expired();
          auto owned = std::make_shared<CommandCall>();
          auto &call = *owned;
          call.request = query;
          call.deadline = deadline;
          auto delivered = call.delivered.get_future();
          // Only private stdout preview has an untagged byte stream. A
          // claimed command keeps the drain even if its caller times out.
          if (preview_ && PreviewPipeWriter::needsFence(query.value("action", std::string()))) {
            if (!preview_->fenceCommand(query.at("action").get_ref<const std::string &>(), budget(3000)))
              return json{{"ok", false}, {"notDispatched", true}, {"error", "Preview frame drain timed out"}};
            call.previewFence = &*preview_;
          }
          if (!commands_.post(window_, owned))
            return json{{"ok", false}, {"error", "Player is stopping"}};
          while (delivered.wait_for(std::chrono::milliseconds(10)) != std::future_status::ready) {
            if (call.waitingForOutput.load() || GetTickCount64() >= deadline ||
                WaitForSingleObject(server_.stoppingHandle(), 0) != WAIT_TIMEOUT) {
              if (commands_.withdraw(owned))
                return CommandCall::expired();
              return json{{"ok", false}, {"outcomeUnknown", true}, {"error", "Player command already dispatched"}};
            }
          }
          if (wait)
            *wait = call.legacyCatalogWait;
          if (call.directSelection.valid()) {
            // Never wait for a player-thread callback during server shutdown.
            while (call.directSelection.wait_for(std::chrono::milliseconds(10)) != std::future_status::ready) {
              if (WaitForSingleObject(server_.stoppingHandle(), 0) != WAIT_TIMEOUT)
                return json{{"ok", false}, {"error", "Player is stopping"}};
              if (presenter_.unknown() || GetTickCount64() >= deadline)
                return json{{"ok", false}, {"outcomeUnknown", true}, {"error", "Wallpaper status unknown after response timeout"}};
            }
            return call.directSelection.get();
          }
          if (call.testKeyReply.valid()) {
            if (call.testKeyReply.wait_for(budget(3000)) == std::future_status::ready) {
              try {
                return call.testKeyReply.get();
              } catch (const std::future_error &) {
                return json{{"ok", false}, {"error", "Diagnostic key delivery cancelled"}};
              }
            }
            return json{{"ok", false}, {"error", "Diagnostic key delivery timed out"}};
          }
          return std::move(call.response);
        };
        const bool legacyList = request.value("action", std::string()) == "listPacks" &&
                                !request.value("asyncRefresh", false);
        CatalogScan pending;
        auto response = CommandCall::withSettingsRetry(server_.stoppingHandle(), [&] {
          return onPlayerThread(request, legacyList ? &pending : nullptr);
        });
        if (!pending.valid())
          return response;
        // Preserve the original replies for older clients. Their blocking wait
        // must stay on the IPC thread while raw input and rendering continue.
        if (pending.wait_for(budget(5000)) != std::future_status::ready)
          return json{{"ok", false}, {"error", "Wallpaper catalog refresh timed out"}};
        auto poll = request;
        poll["catalogRefreshRevision"] = response.at("result").at("pendingCatalogRevision");
        return onPlayerThread(poll);
      }))
    throw std::runtime_error("Cannot start local control pipe");
  struct OneShotTimer {
    HANDLE handle = nullptr;
    bool armed = false;
    FramePacer::Time deadline{};
    ~OneShotTimer() {
      if (handle)
        CloseHandle(handle);
    }
    bool arm(FramePacer::Time now, FramePacer::Duration left) noexcept {
      if (!handle)
        return false;
      if (armed && now + left == deadline)
        return true;
      LARGE_INTEGER due{};
      due.QuadPart = FramePacer::relativeHundredNanoseconds((now + left) - FramePacer::Clock::now());
      armed = SetWaitableTimer(handle, &due, 0, nullptr, nullptr, FALSE) != FALSE;
      if (armed)
        deadline = now + left;
      return armed;
    }
    void cancel() noexcept {
      if (armed) {
        CancelWaitableTimer(handle);
        armed = false;
      }
    }
  };
  // CREATE_WAITABLE_TIMER_HIGH_RESOLUTION (Windows 10 1803+).
  // Use a literal for compilation with older Windows SDK headers.
  constexpr DWORD HighResolutionTimerFlag = 0x00000002u;
  OneShotTimer frameTimer;
  frameTimer.handle = CreateWaitableTimerExW(nullptr, nullptr, HighResolutionTimerFlag,
                                             TIMER_MODIFY_STATE | SYNCHRONIZE);
  highResolutionWait_ = frameTimer.handle != nullptr;
  bool workerWakeEnabled = true;
  MSG msg{};
  bool running = true;
  while (running) {
    drainPresentation();
    // Even a continuous WM_INPUT/IPC load cannot starve a due frame
    // indefinitely.
    const auto dispatchLimit = FramePacer::Clock::now() + std::chrono::milliseconds(1);
    for (unsigned count = 0; count < 64 && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE); ++count) {
      if (msg.message == WM_QUIT) {
        running = false;
        break;
      }
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
      drainPresentation();
      if (FramePacer::Clock::now() >= dispatchLimit)
        break;
    }
    if (!running)
      break;
    pumpGameInput();
    if (liveFrames_.active(packId_)) liveFrames_.poll();
    if (WaitForSingleObject(server_.stoppingHandle(), 0) == WAIT_OBJECT_0) {
      DestroyWindow(window_);
      break;
    }
    finishSelection();
    startSavedWallpaper();
    startupDevice_.Reset(); // No waiting, retained scene or device cache across event-loop turns.
    startReconnect();
    if (scene_.plugin.exited(packId_, error_))
      pluginFailed();
    if (preview_ && pluginRecoveryPending_)
      break;
    if (pluginRecoveryPending_ && !sessionLocked_ && !monitorSuspendAt_ && !graphicsSuspended_ &&
        !deviceRetryAt_ && !outputRetryAt_ && !selection_) {
      const auto prefix = packId_ + ": ";
      const auto failure = error_.rfind(prefix, 0) == 0 ? error_ : prefix + error_;
      fallBackAfterWallpaperFailure();
      error_ = failure;
      continue;
    }
    if (temporaryPauseOwner_ && WaitForSingleObject(temporaryPauseOwner_, 0) == WAIT_OBJECT_0) {
      CloseHandle(temporaryPauseOwner_);
      temporaryPauseOwner_ = nullptr;
      temporaryPauseOwnerPid_ = 0;
      paused_ = persistedPaused_;
      updateVisibility();
    }
    const auto now = FramePacer::Clock::now();
    if (monitorSuspendAt_ && now >= *monitorSuspendAt_) {
      // A display notification can still be in flight when the deadline expires.
      chooseMonitor(true);
      if (monitorSuspendAt_)
        suspendGraphics();
      continue;
    }
    // The attached composition chain owns the host GPU queue and its
    // removal fence. Monitor that fence even while a static scene sleeps.
    const auto chain = scene_.plugin ? scene_.plugin->compositionOutput() : nullptr;
    const auto removed = chain ? chain->removedEvent : renderer_.deviceRemovedEvent();
    if (!deviceRetryAt_ && !monitorSuspendAt_ &&
        ((removed && WaitForSingleObject(removed, 0) == WAIT_OBJECT_0) ||
         (!renderer_.hasRenderTarget() && gpuDeviceLost())))
      scheduleDeviceRecovery("Graphics device was lost");
    if (deviceRetryAt_ && now >= *deviceRetryAt_) {
      recoverGraphics();
      continue;
    }
    if (!deviceRetryAt_ && outputRetryAt_ && now >= *outputRetryAt_) {
      chooseMonitor(true);
      continue;
    }
    const bool canRetryWallpaper = missingWallpaper_ && !selection_ && !sessionLocked_ && !deviceRetryAt_ &&
                                   hasMonitor_ && !graphicsSuspended_ && !outputRetryAt_;
    if (canRetryWallpaper && now >= missingWallpaper_->retryAt) {
      retryMissingWallpaper(now);
      continue;
    }
    pacer_.setRate(renderFps());
    auto requestedInterval = scene_.plugin && !scene_.plugin.pending() && !scene_.plugin.suspended() && scene_.plugin.delay > 0 &&
                                   !renderer_.presentPending()
        ? std::chrono::milliseconds(scene_.plugin.delay) : std::chrono::milliseconds(0);
    // Even repeated invalidations from sliders and rapid keys obey the cap.
    if (preview_ || renderer_.lastPresentResult() != S_OK)
      requestedInterval = std::max(requestedInterval, std::chrono::milliseconds(1));
    const auto workerWake = workerWakeEnabled && !deviceRetryAt_ && scene_.plugin.mailboxPending()
        ? scene_.plugin->pendingWakeHandle() : nullptr;
    auto plan = deviceRetryAt_
        ? FramePacer::Plan{false, true, *deviceRetryAt_ - now}
        : pacer_.plan(now, scene_.plugin.pending() ||
                           ((!preview_ || (preview_->ready && !paused_)) && renderer_.hasRenderTarget() &&
                               (offscreenOnly() || (visible_ && outputReady()))),
                      frame_.needed(), hasMotion(), requestedInterval, scene_.plugin.pending(), workerWake != nullptr);
    const auto wallpaperRetryAt = canRetryWallpaper
        ? std::optional{missingWallpaper_->retryAt} : std::nullopt;
    for (const auto &retry : {monitorSuspendAt_, deviceRetryAt_ ? std::nullopt : outputRetryAt_,
                             wallpaperRetryAt}) {
      if (retry && !plan.due) {
        const auto remaining = *retry - now;
        if (!plan.timed || remaining < plan.remaining)
          plan = {false, true, remaining};
      }
    }
    if (plan.due) {
      if (!scene_.plugin.pending() && !ignoreSwapWait_ && renderer_.frameReady()) {
        const auto immediate = WaitForSingleObject(renderer_.frameReady(), 0);
        if (immediate == WAIT_TIMEOUT) {
          const auto timeout = swapWait_.waitMilliseconds(FramePacer::Clock::now());
          if (timeout) {
            HANDLE waits[6] = {renderer_.frameReady(), server_.stoppingHandle()};
            DWORD count = 2;
            if (selection_)
              waits[count++] = selection_->completed.get();
            if (temporaryPauseOwner_)
              waits[count++] = temporaryPauseOwner_;
            if (removed)
              waits[count++] = removed;
            if (const auto relayEvent = gameInput_.event())
              waits[count++] = relayEvent;
            const DWORD ready = MsgWaitForMultipleObjectsEx(
                count, waits, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            // The event may be auto-reset. Do not poll after consuming it.
            if (ready == WAIT_OBJECT_0) {
              swapWait_.ready();
              render();
            } else if (ready == WAIT_TIMEOUT) {
              if (!swapWait_.waitMilliseconds(FramePacer::Clock::now()))
                render();
            } else if (ready == WAIT_FAILED) {
              ignoreSwapWait_ = true;
              error_ = "DXGI frame-latency wait failed; continuing without the "
                       "wait object.";
            }
            // Input/IPC wakes retain the original frame deadline. An absent
            // latency event cannot indefinitely prevent rendering.
            continue;
          }
        } else if (immediate == WAIT_OBJECT_0) {
          swapWait_.ready();
        } else if (immediate == WAIT_FAILED) {
          ignoreSwapWait_ = true;
          error_ = "DXGI frame-latency wait failed; continuing without the "
                   "wait object.";
        }
      }
      render();
      continue;
    }
    swapWait_.cancelPending();
    DWORD timeout = gameInput_.timeout(), count = 1, timerIndex = MAXDWORD;
    HANDLE waits[8] = {server_.stoppingHandle()};
    if (selection_)
      waits[count++] = selection_->completed.get();
    const DWORD workerIndex = count;
    if (workerWake)
      waits[count++] = workerWake;
    if (const auto relayEvent = gameInput_.event())
      waits[count++] = relayEvent;
    if (scene_.plugin && scene_.plugin->exitHandle())
      waits[count++] = scene_.plugin->exitHandle();
    if (temporaryPauseOwner_)
      waits[count++] = temporaryPauseOwner_;
    if (removed && !deviceRetryAt_ && !monitorSuspendAt_)
      waits[count++] = removed;
    if (plan.timed) {
      if (frameTimer.arm(now, plan.remaining)) {
        timerIndex = count;
        waits[count++] = frameTimer.handle;
      } else {
        highResolutionWait_ = false;
        timeout = std::min<DWORD>(timeout, FramePacer::ceilingMilliseconds(plan.remaining));
      }
    } else
      frameTimer.cancel();
    const auto wake = MsgWaitForMultipleObjectsEx(count, count ? waits : nullptr, timeout,
                                                  QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    if (workerWake && wake == WAIT_OBJECT_0 + workerIndex) {
      // Record the auto-reset reply before dispatching any messages that
      // might replace this session. Only the normal render path reads it.
      scene_.plugin->consumePendingWake(workerWake);
      pacer_.completionSignaled();
    }
    if (timerIndex != MAXDWORD && wake == WAIT_OBJECT_0 + timerIndex)
      frameTimer.armed = false;
    if (wake == WAIT_FAILED) {
      if (workerWake) {
        // Retry the same operation with the ordinary 1 ms poll fallback.
        workerWakeEnabled = false;
        continue;
      }
      // A broken optional wait handle must not create an unbounded spin.
      frameTimer.cancel();
      if (frameTimer.handle) {
        CloseHandle(frameTimer.handle);
        frameTimer.handle = nullptr;
      }
      highResolutionWait_ = false;
      error_ = "Frame wait failed; using the message-queue fallback.";
      HANDLE essential[] = {server_.stoppingHandle(), selection_ ? selection_->completed.get() : nullptr};
      const auto fallbackTimeout = plan.timed
          ? std::min<DWORD>(timeout, FramePacer::ceilingMilliseconds(plan.remaining)) : timeout;
      if (MsgWaitForMultipleObjectsEx(selection_ ? 2 : 1, essential, fallbackTimeout,
                                      QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_FAILED)
        Sleep(10);
    }
  }
  cancelSelection("Player is stopping");
  if (preview_) preview_->requestStop();
  server_.stop();
  displayGuard_.stop();
  gameInput_.stop();
  keyboard_.reset();
  if (temporaryPauseOwner_)
    CloseHandle(temporaryPauseOwner_);
  if (tray_.hWnd)
    Shell_NotifyIconW(NIM_DELETE, &tray_);
  if (icon_)
    DestroyIcon(icon_);
  return 0;
}
static json selfTest(const Options &o) {
  auto config = PlayerConfig::load(o.root);
  NativeRenderer renderer;
  EffekseerBackend backend;
  std::string error;
  if (!renderer.initialize(nullptr, 1920, 720, true, error))
    throw std::runtime_error(error);
  if (!backend.Initialize(renderer.device(), renderer.context(), 2048))
    throw std::runtime_error(backend.LastError());
  backend.Resize(1920, 720);
  auto sample = o.root / L"vendor-source/windows-native/effekseer/EffekseerForCpp1.80.8/"
                         L"Examples/Resources/Laser01.efkefc";
  int id = backend.LoadEffect(sample);
  if (id < 0)
    throw std::runtime_error(backend.LastError());
  int left = backend.PlayAt(id, 384, 432, 1), right = backend.PlayAt(id, 1536, 288, 1);
  if (left < 0 || right < 0)
    throw std::runtime_error("Cannot create diagnostic effect instances");
  auto background = o.root / L"artifacts/paintball-audit/T_CanvasBG_01.png";
  if (fs::exists(background) && !renderer.loadBackground(background, error))
    throw std::runtime_error(error);
  for (int i = 0; i < 12; ++i) {
    renderer.beginFrame();
    backend.Update(1.0f / 60);
    if (!backend.Draw())
      throw std::runtime_error(backend.LastError());
  }
  fs::path output = o.root / L"artifacts/native-player";
  fs::create_directories(output);
  if (!renderer.saveFrame(output / L"offscreen-diagnostic.png", error))
    throw std::runtime_error(error);
  json report = {{"ok", true},
                 {"renderer", "D3D11 WARP offscreen"},
                 {"windowsShown", 0},
                 {"rawInputRegistered", false},
                 {"calibrationRevision", config.revision},
                 {"calibratedKeys", config.keys().size()},
                 {"diagnosticEffect", "Effekseer vendor Laser01 (not FM Paintball)"},
                 {"activeEffects", backend.ActiveEffectCount()},
                 {"activeParticles", backend.ActiveParticleCount()},
                 {"nativePaintballReady", false},
                 {"image", utf8((output / L"offscreen-diagnostic.png").wstring())}};
  backend.StopAll();
  if (backend.HasActiveEffects())
    throw std::runtime_error("Effects did not stop");
  writeJson(output / L"self-test.json", report);
  return report;
}
int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
  if (const auto helper = KeyboardTaskbar::runHelper())
    return *helper;
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  HANDLE single = nullptr;
  bool previewStream = false;
  try {
    auto o = options();
    previewStream = o.previewStream;
    // The manager can query/stop a legacy elevated instance. Playback,
    // previews and import trials must always start as an ordinary user.
    if (o.command.empty() && o.executionPolicyCommand.empty() && !o.probe && processElevated())
      throw std::runtime_error("Start Action75 from the ordinary desktop, without administrator privileges");
    if (previewStream)
      SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    if (o.importTrial) {
      SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
      const auto resultFile = o.root / L"trial-result.json";
      json result;
      try {
        Player candidate(std::move(o));
        result = candidate.trialWallpaper();
      } catch (const std::exception &error) {
        result = {{"ok", false}, {"error", error.what()}};
      }
      writeJson(resultFile, result);
      if (SUCCEEDED(com))
        CoUninitialize();
      return result.value("ok", false) ? 0 : 1;
    }
    if (!o.executionPolicyCommand.empty()) {
      // Offline import must prompt before the separately isolated trial
      // starts; this command has no renderer and cannot execute a package.
      const auto request = json::parse(o.executionPolicyCommand);
      if (request.at("action") == "setPackExecutionPolicy" && !request.contains("trialDirectory")) {
        const std::wstring name = L"Local\\" + o.rootEndpoint;
        single = CreateMutexW(nullptr, TRUE, name.c_str());
        if (!single || GetLastError() == ERROR_ALREADY_EXISTS)
          throw std::runtime_error("A player is running; use its verified execution policy endpoint");
      }
      const auto result = executionPolicyCommand(request,o.policyRoot(),o.policyStateDir());
      stdoutJson({{"ok",true},{"result",result}});
      if (single) CloseHandle(single);
      if (SUCCEEDED(com)) CoUninitialize();
      return 0;
    }

    if (!o.command.empty()) {
      auto result = commandForRuntime(o);
      stdoutJson(result);
      if (SUCCEEDED(com))
        CoUninitialize();
      return result.value("ok", false) ? 0 : 1;
    }
    if (o.selfTest) {
      stdoutJson(selfTest(o));
      if (SUCCEEDED(com))
        CoUninitialize();
      return 0;
    }
    if (o.probe) {
      auto config = PlayerConfig::load(o.root);
      json out = {{"calibrationRevision", config.revision},
                  {"calibratedKeys", config.keys().size()},
                  {"devices", json::array()},
                  {"monitors", json::array()}};
      const auto devices = RawKeyboard::enumerate(config.deviceGroup);
      if (!devices)
        throw std::runtime_error("Cannot enumerate keyboard devices");
      for (const auto &d : *devices)
        out["devices"].push_back({{"id", utf8(d.path)}, {"selected", d.selected}});
      for (const auto &m : monitors())
        out["monitors"].push_back({{"device", utf8(m.device)},
                                   {"width", m.bounds.right - m.bounds.left},
                                   {"height", m.bounds.bottom - m.bounds.top},
                                   {"primary", m.primary}});
      stdoutJson({{"ok", true}, {"result", out}});
      if (SUCCEEDED(com))
        CoUninitialize();
      return 0;
    }
    std::wstring name = L"Local\\" + o.pipe;
    single = CreateMutexW(nullptr, TRUE, name.c_str());
    if (!single)
      throw std::runtime_error("Cannot acquire player instance lock");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
      if (single)
        CloseHandle(single);
      if (SUCCEEDED(com))
        CoUninitialize();
      return 0;
    }
    int result = 0;
    {
      Player app(std::move(o));
      result = app.run();
    }
    if (single)
      CloseHandle(single);
    if (SUCCEEDED(com))
      CoUninitialize();
    return result;
  } catch (const std::exception &e) {
    if (!previewStream)
      stdoutJson({{"ok", false}, {"error", e.what()}});
    if (single)
      CloseHandle(single);
    if (SUCCEEDED(com))
      CoUninitialize();
    return 1;
  }
}
