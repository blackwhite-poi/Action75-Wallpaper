#include "NativePath.h"
#include "NativePluginSession.h"
#include "Dx12Output.h"
#include "NativePluginWire.h"
#include "NativeBuiltinEndpoint.h"
#include "OfficialWorkerToken.h"
#include <userenv.h>
#include <aclapi.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <sddl.h>
#include <objbase.h>
#include <filesystem>
#include <cstdio>
#include <mutex>
#include <iterator>
#include <new>
#include <optional>
#include <sstream>
#include <string_view>
#include <vector>
#include <cstring>
#include <stdexcept>
#ifdef ACTION75_WORKER_HANG_DIAGNOSTICS
#include <dbghelp.h>
#endif

namespace action75 {
namespace fs = std::filesystem;
using namespace worker;
namespace {
#ifdef ACTION75_WORKER_HANG_DIAGNOSTICS
std::string captureWorkerTimeout(HANDLE process, const char *operation, std::string &detail) {
  try {
    const auto directory = [] {
      if (const wchar_t *override = _wgetenv(L"ACTION75_HANG_DUMP_DIR"); override && *override)
        return fs::absolute(override);
      if (const wchar_t *local = _wgetenv(L"LOCALAPPDATA"); local && *local)
        return fs::path(local) / L"Action75Wallpaper-HangDiagnostics";
      return fs::path{};
    }();
    if (directory.empty())
      return "unavailable(no-local-directory)";
    const DWORD pid = GetProcessId(process);
    if (!pid || WaitForSingleObject(process, 0) != WAIT_TIMEOUT)
      return "unavailable(worker-exited)";

    // DbgHelp is single-threaded. Candidate loads and active playback can time out together.
    static std::mutex dumpMutex;
    std::lock_guard lock(dumpMutex);
    fs::create_directories(directory);
    unsigned dumpCount = 0;
    for (const auto &file : fs::directory_iterator(directory)) {
      if (file.path().extension() == L".dmp" && ++dumpCount >= 8)
        return "unavailable(directory-limit)";
    }
    static const auto writeDump = [] {
      HMODULE dbghelp = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      return dbghelp ? reinterpret_cast<decltype(&MiniDumpWriteDump)>(
                           GetProcAddress(dbghelp, "MiniDumpWriteDump")) : nullptr;
    }();
    if (!writeDump)
      return "unavailable(dbghelp)";
    const auto name = "worker-" + std::to_string(pid) + '-' + operation + '-' +
                      std::to_string(GetTickCount64()) + ".dmp";
    const auto finalPath = directory / name;
    auto temporaryPath = finalPath;
    temporaryPath += L".partial";
    Handle file(CreateFileW(temporaryPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, nullptr));
    if (file.value == INVALID_HANDLE_VALUE)
      return "failed(create=" + std::to_string(GetLastError()) + ')';

    MINIDUMP_USER_STREAM stream{CommentStreamA, static_cast<ULONG>(detail.size() + 1), detail.data()};
    MINIDUMP_USER_STREAM_INFORMATION streams{1, &stream};
    constexpr auto type = static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpFilterMemory);
    const BOOL captured = writeDump(process, pid, file.value, type, nullptr, &streams, nullptr);
    const DWORD captureError = captured ? ERROR_SUCCESS : GetLastError();
    file.reset();
    if (captured && MoveFileW(temporaryPath.c_str(), finalPath.c_str()))
      return name;
    const DWORD error = captured ? GetLastError() : captureError;
    DeleteFileW(temporaryPath.c_str());
    return "failed(write=" + std::to_string(error) + ')';
  } catch (...) {
    return "failed(filesystem)";
  }
}
#endif

void check(bool ok, const char *operation) {
  if (!ok)
    throw std::runtime_error(std::string(operation) + " (Win32 " + std::to_string(GetLastError()) +
                             ")");
}
void checkHr(HRESULT hr, const char *operation) {
  if (FAILED(hr))
    throw std::runtime_error(std::string(operation) + " (HRESULT " + std::to_string(hr) + ")");
}
std::wstring hostFile() {
  std::wstring path(32768, 0);
  auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
  check(length && length < path.size(), "Locate player");
  path.resize(length);
  return path;
}
struct LocalMemory {
  HLOCAL value = nullptr;
  ~LocalMemory() {
    if (value)
      LocalFree(value);
  }
};
struct Attributes {
  LPPROC_THREAD_ATTRIBUTE_LIST list;
  std::vector<char> storage;
  explicit Attributes(bool ordinary = false) {
    SIZE_T size = 0;
    const DWORD count = ordinary ? 2 : 3; // handle allowlist, job, optional AppContainer.
    InitializeProcThreadAttributeList(nullptr, count, 0, &size);
    storage.resize(size);
    list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    check(InitializeProcThreadAttributeList(list, count, 0, &size), "Allocate worker attributes");
  }
  ~Attributes() { DeleteProcThreadAttributeList(list); }
};
void textField(char *dest, size_t size, const char *source) {
  size_t n = source ? strnlen_s(source, size) : 0;
  if (n >= size)
    throw std::runtime_error("Wallpaper IPC string exceeds its limit");
  if (n)
    memcpy(dest, source, n);
  dest[n] = 0;
}
// A versioned import can exceed MAX_PATH even when the author's original
// folder is short. Use one path representation for enumeration and file opens.
fs::path extendedPath(const fs::path &path) {
  auto name = fs::absolute(path).lexically_normal().make_preferred().wstring();
  if (name.rfind(LR"(\\?\)", 0) == 0) return name;
  if (name.rfind(LR"(\\)", 0) == 0) return LR"(\\?\UNC\)" + name.substr(2);
  return LR"(\\?\)" + name;
}
bool ordinaryPath(const fs::path &path) {
  DWORD flags = GetFileAttributesW(path.c_str());
  return flags != INVALID_FILE_ATTRIBUTES && !(flags & FILE_ATTRIBUTE_REPARSE_POINT);
}
void checkCancellation(HANDLE cancel, ID3D12Device *device = nullptr, ID3D12Device **cancelledDevice = nullptr) {
  if (!cancel)
    return;
  const auto state = WaitForSingleObject(cancel, 0);
  if (state == WAIT_OBJECT_0) {
    if (device && cancelledDevice) {
      device->AddRef();
      *cancelledDevice = device;
    }
    throw std::runtime_error("Wallpaper selection cancelled");
  }
  check(state == WAIT_TIMEOUT, "Check wallpaper cancellation");
}
// Share one backoff budget across the pack and worker executable.
struct StageRetry {
  DWORD waited = 0;
  unsigned retries = 0;
  bool exhausted = false;
  std::string lastFile;
  const char *lastOperation = "";
  uint64_t lastOffset = 0;

  void backoff(DWORD code, const char *operation, const fs::path &label, uint64_t offset,
               HANDLE cancel, DWORD &delay) {
    constexpr DWORD budget = 2000;
    const bool busy = code == ERROR_SHARING_VIOLATION || code == ERROR_LOCK_VIOLATION;
    lastFile = label.generic_u8string();
    lastOperation = operation;
    lastOffset = offset;
    if (!busy || waited >= budget) {
      exhausted = busy;
      throw std::runtime_error(std::string(operation) + " staged source (Win32 " + std::to_string(code) +
          ") retries=" + std::to_string(retries) + " stage_wait_ms=" +
          std::to_string(waited) + " source=" + lastFile + " offset=" + std::to_string(offset));
    }
    const DWORD pause = (std::min)(delay, budget - waited);
    if (cancel) {
      const auto state = WaitForSingleObject(cancel, pause);
      if (state == WAIT_OBJECT_0)
        throw std::runtime_error("Wallpaper selection cancelled");
      check(state == WAIT_TIMEOUT, "Wait for staged source");
    } else {
      Sleep(pause);
    }
    waited += pause;
    ++retries;
    delay = (std::min)(delay * 2, 250UL);
  }
};
void copyNewFile(const fs::path &source, const fs::path &dest, HANDLE cancel,
                 StageRetry &retry, const fs::path &label) {
  Handle in;
  DWORD delay = 25;
  for (;;) {
    checkCancellation(cancel);
    HANDLE file = CreateFileW(source.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
      in.reset(file);
      break;
    }
    retry.backoff(GetLastError(), "Open", label, 0, cancel, delay);
  }
  BY_HANDLE_FILE_INFORMATION info{};
  check(GetFileInformationByHandle(in.value, &info), "Inspect staged source");
  if (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))
    throw std::runtime_error("Unsupported staged file");
  Handle out(CreateFileW(dest.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL,
                         nullptr));
  check(out.value != INVALID_HANDLE_VALUE, "Create staged file");
  char buffer[65536];
  DWORD n = 0, written = 0;
  LARGE_INTEGER offset{};
  for (;;) {
    checkCancellation(cancel);
    if (!ReadFile(in.value, buffer, sizeof(buffer), &n, nullptr)) {
      // A byte-range lock can allow Open but fail a later block. Resume on the
      // same handle at the first unwritten byte, never re-copy a completed block.
      retry.backoff(GetLastError(), "Read", label, offset.QuadPart, cancel, delay);
      check(SetFilePointerEx(in.value, offset, nullptr, FILE_BEGIN), "Seek staged source");
      continue;
    }
    if (!n)
      break;
    check(WriteFile(out.value, buffer, n, &written, nullptr) && written == n, "Write staged file");
    offset.QuadPart += written;
    delay = 25;
  }
}
void copyPack(const fs::path &root, const fs::path &destination, HANDLE cancel, StageRetry &retry) {
  check(ordinaryPath(root), "Invalid wallpaper directory");
  fs::create_directory(destination);
  size_t count = 0;
  uintmax_t bytes = 0;
  for (const auto &item : fs::recursive_directory_iterator(root)) {
    checkCancellation(cancel);
    if (++count > 512 || !ordinaryPath(item.path()))
      throw std::runtime_error("Unsupported wallpaper tree");
    auto target = destination / item.path().lexically_relative(root);
    if (item.is_directory())
      fs::create_directory(target);
    else {
      if (!item.is_regular_file() || (bytes += item.file_size()) > (128ull << 20))
        throw std::runtime_error("Unsupported wallpaper file");
      // A new file inherits the private staging ACL. Never preserve source permissions.
      copyNewFile(item.path(), target, cancel, retry, fs::path("pack") / item.path().lexically_relative(root));
    }
  }
}
std::wstring idString() {
  GUID guid{};
  checkHr(CoCreateGuid(&guid), "Allocate worker identity");
  wchar_t buffer[64]{};
  StringFromGUID2(guid, buffer, 64);
  return std::wstring(buffer + 1, 36);
}
constexpr std::wstring_view StagePrefix = L"Action75-worker-";
constexpr std::wstring_view OrdinaryStagePrefix = L"Action75-ordinary-worker-";
constexpr std::wstring_view CleanupSuffix = L".cleanup";
constexpr char CleanupRecord[] = "Action75WorkerCleanupV1";
constexpr char PendingExitTag[] = "Action75WorkerCleanupV2";
constexpr unsigned CleanupBatch = 16;
// A scan is bounded. If a scan filled its quota, or a worker was still locked
// at shutdown, the next launch can make progress without restarting the player.
std::atomic<ULONGLONG> nextCleanupScan{0};

void requestCleanupScan() noexcept {
  ULONGLONG idle = MAXULONGLONG;
  nextCleanupScan.compare_exchange_strong(idle, GetTickCount64() + 60000, std::memory_order_relaxed);
}

struct PendingExitRecord {
  char tag[sizeof(PendingExitTag)];
  DWORD pid;
  FILETIME created;
};

void cleanupDiagnostic(const char *operation, unsigned long error) noexcept {
  char text[160]{};
  std::snprintf(text, sizeof(text), "Action75 Worker cleanup: %s (0x%08lX)\n", operation, error);
  OutputDebugStringA(text);
}

DWORD removeStage(const fs::path &stage) {
  if (stage.empty())
    return ERROR_SUCCESS;
  const auto path = extendedPath(stage);
  const auto flags = GetFileAttributesW(path.c_str());
  if (flags == INVALID_FILE_ATTRIBUTES) {
    const auto error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? ERROR_SUCCESS : error;
  }
  if (!(flags & FILE_ATTRIBUTE_DIRECTORY) || (flags & FILE_ATTRIBUTE_REPARSE_POINT))
    return ERROR_INVALID_NAME;
  std::error_code error;
  fs::remove_all(path, error);
  return static_cast<DWORD>(error.value());
}

std::wstring_view stageIdentity(std::wstring_view fileName,
                                std::wstring_view prefix = StagePrefix) noexcept {
  constexpr size_t GuidSize = 36;
  if (fileName.size() != prefix.size() + GuidSize ||
      fileName.substr(0, prefix.size()) != prefix)
    return {};
  const auto identity = fileName.substr(prefix.size(), GuidSize);
  for (size_t i = 0; i < identity.size(); ++i) {
    const bool separator = i == 8 || i == 13 || i == 18 || i == 23;
    const auto c = identity[i];
    const bool hex = (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'F') ||
                     (c >= L'a' && c <= L'f');
    if (separator ? c != L'-' : !hex)
      return {};
  }
  return identity;
}

bool cleanupReady(const char *bytes, DWORD size) noexcept {
  if (size == sizeof(CleanupRecord) - 1)
    return std::memcmp(bytes, CleanupRecord, size) == 0;
  PendingExitRecord record{};
  if (size != sizeof(record))
    return false;
  std::memcpy(&record, bytes, sizeof(record));
  if (std::memcmp(record.tag, PendingExitTag, sizeof(PendingExitTag)) != 0 || !record.pid)
    return false;
  if (!record.created.dwLowDateTime && !record.created.dwHighDateTime)
    return false;
  Handle process(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, record.pid));
  if (!process.value)
    return GetLastError() == ERROR_INVALID_PARAMETER;
  const auto state = WaitForSingleObject(process.value, 0);
  if (state == WAIT_OBJECT_0)
    return true;
  if (state != WAIT_TIMEOUT)
    return false;
  // A recycled PID does not identify the Worker that owned this stage.
  FILETIME created{}, exit{}, kernel{}, user{};
  return GetProcessTimes(process.value, &created, &exit, &kernel, &user) &&
         CompareFileTime(&created, &record.created) != 0;
}

bool profileRemoved(HRESULT result) noexcept {
  return SUCCEEDED(result) || result == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) ||
         result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
}

void recordPendingCleanup(const fs::path &stage, HANDLE awaitingExit = nullptr,
                          Handle *lease = nullptr) {
  if (stage.empty())
    return;
  const void *record = CleanupRecord;
  DWORD size = sizeof(CleanupRecord) - 1;
  PendingExitRecord pending{};
  if (awaitingExit) {
    pending.pid = GetProcessId(awaitingExit);
    FILETIME exit{}, kernel{}, user{};
    if (!pending.pid || !GetProcessTimes(awaitingExit, &pending.created, &exit, &kernel, &user)) {
      cleanupDiagnostic("identify pending Worker", GetLastError());
      return;
    }
    std::memcpy(pending.tag, PendingExitTag, sizeof(PendingExitTag));
    record = &pending;
    size = sizeof(pending);
  }
  Handle local;
  auto &marker = lease ? *lease : local;
  if (marker.value) {
    if (!SetFilePointerEx(marker.value, {}, nullptr, FILE_BEGIN)) {
      cleanupDiagnostic("rewind pending cleanup", GetLastError());
      return;
    }
  } else {
    auto path = extendedPath(stage);
    path += CleanupSuffix;
    const auto file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
      const auto error = GetLastError();
      if (error != ERROR_FILE_EXISTS)
        cleanupDiagnostic("record pending cleanup", error);
      return;
    }
    marker.reset(file);
  }
  DWORD bytes = 0;
  if (!WriteFile(marker.value, record, size, &bytes, nullptr) || bytes != size)
    cleanupDiagnostic("record pending cleanup", GetLastError());
}

// Old players wrote a cleanup record only after a failed shutdown. Match the
// private ACL created in launch(), including the SID derived from this GUID.
bool ownedStage(HANDLE directory, const std::wstring &profile) {
  LocalMemory descriptor;
  PSID owner = nullptr;
  PACL acl = nullptr;
  SECURITY_DESCRIPTOR_CONTROL control{};
  DWORD revision = 0, needed = 0;
  alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
  if (GetSecurityInfo(directory, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                      &owner, nullptr, &acl, nullptr, &descriptor.value) != ERROR_SUCCESS ||
      !owner || !acl || acl->AceCount != (profile.empty() ? 2 : 3) ||
      !GetSecurityDescriptorControl(descriptor.value, &control, &revision) ||
      !(control & SE_DACL_PROTECTED) ||
      !GetTokenInformation(GetCurrentProcessToken(), TokenUser, user, sizeof(user), &needed) ||
      !EqualSid(owner, reinterpret_cast<TOKEN_USER *>(user)->User.Sid))
    return false;
  PSID sid = nullptr;
  if (!profile.empty() && FAILED(DeriveAppContainerSidFromAppContainerName(profile.c_str(), &sid)))
    return false;
  unsigned matches = 0;
  for (DWORD i = 0; i < acl->AceCount; ++i) {
    void *entry = nullptr;
    if (!GetAce(acl, i, &entry))
      break;
    const auto ace = static_cast<ACCESS_ALLOWED_ACE *>(entry);
    if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE ||
        ace->Header.AceFlags != (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE))
      break;
    if (ace->Mask == FILE_ALL_ACCESS && IsWellKnownSid(&ace->SidStart, WinCreatorOwnerRightsSid))
      matches |= 1;
    if (ace->Mask == FILE_ALL_ACCESS && IsWellKnownSid(&ace->SidStart, WinLocalSystemSid))
      matches |= 2;
    if (sid && ace->Mask == (FILE_GENERIC_READ | FILE_GENERIC_EXECUTE) && EqualSid(&ace->SidStart, sid))
      matches |= 4;
  }
  if (sid) FreeSid(sid);
  return matches == (profile.empty() ? 3u : 7u);
}

bool oldStage(const BY_HANDLE_FILE_INFORMATION &info) noexcept {
  FILETIME now{};
  GetSystemTimeAsFileTime(&now);
  const auto ticks = [](FILETIME t) { return (ULONGLONG{t.dwHighDateTime} << 32) | t.dwLowDateTime; };
  constexpr ULONGLONG day = 24ull * 60 * 60 * 10000000;
  return ticks(info.ftCreationTime) && ticks(info.ftLastWriteTime) &&
         ticks(info.ftCreationTime) < ticks(now) - day && ticks(info.ftLastWriteTime) < ticks(now) - day;
}

bool dispose(Handle &file) {
  FILE_DISPOSITION_INFO disposition{TRUE};
  if (!SetFileInformationByHandle(file.value, FileDispositionInfo, &disposition, sizeof(disposition)))
    return false;
  file.reset();
  return true;
}

constexpr DWORD NoFollow = FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS;

// Pin every component before deleting anything. Never walk a junction or use a
// second path-based remove_all which could see a different tree after validation.
bool reclaimStage(const fs::path &stage, const std::wstring &profile, bool recorded,
                  unsigned &attempts) {
  std::deque<Handle> tree;
  tree.emplace_back(CreateFileW(stage.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES | DELETE,
                                FILE_SHARE_READ, nullptr, OPEN_EXISTING, NoFollow, nullptr));
  if (tree.front().value == INVALID_HANDLE_VALUE) {
    if (!recorded || GetLastError() != ERROR_FILE_NOT_FOUND)
      return false;
    ++attempts;
    return true; // Profile-only retry after the directory was already removed.
  }
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(tree.front().value, &info) ||
      !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || (!recorded && !oldStage(info)) ||
      !ownedStage(tree.front().value, profile))
    return false;

  // An unrecorded partial stage is intentionally ineligible. Old interrupted
  // copies can sort first forever and must not consume the whole scan quota.
  if (!recorded && GetFileAttributesW((stage / L"Action75WallpaperWorker.exe").c_str()) ==
                       INVALID_FILE_ATTRIBUTES)
    return false;
  std::deque<fs::path> directories{stage};
  Handle *image = nullptr;
  bool pack = false;
  for (size_t i = 0; i < directories.size(); ++i) {
    std::error_code ec;
    for (fs::directory_iterator it(directories[i], ec), end; !ec && it != end; it.increment(ec)) {
      if (tree.size() >= 515) // stage + exe + pack + copyPack's 512 entries
        return false;
      const auto &path = it->path();
      const bool exe = !i && (path.filename() == L"Action75WallpaperWorker.exe" || (profile.empty() && path.filename() == L"Action75DataWorker.exe"));
      // An open executable image denies write access even for a suspended
      // Worker. Keep the exclusive handle through disposition to block launches.
      const DWORD access = FILE_READ_ATTRIBUTES | DELETE | (exe ? GENERIC_WRITE : 0);
      tree.emplace_back(CreateFileW(path.c_str(), access, exe ? 0 : FILE_SHARE_READ,
                                    nullptr, OPEN_EXISTING, NoFollow, nullptr));
      if (tree.back().value == INVALID_HANDLE_VALUE ||
          !GetFileInformationByHandle(tree.back().value, &info) ||
          (info.dwFileAttributes & FILE_ATTRIBUTE_READONLY))
        return false;
      if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        // Confined stages may never contain links. An ordinary author can
        // add files itself; remove only a recorded nested reparse *link*
        // using its no-follow handle, never enumerate or touch its target.
        if (!profile.empty() || !recorded || !i)
          return false;
        continue;
      }
      const bool directory = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
      if (!directory && info.nNumberOfLinks != 1)
        return false;
      if (!i) {
        if (exe && !directory)
          image = &tree.back();
        else if (directory && path.filename() == L"pack")
          pack = true;
        else
          return false;
      }
      if (directory)
        directories.push_back(path);
    }
    if (ec)
      return false;
  }
  if (!recorded && (!image || !pack))
    return false;
  ++attempts;
  // Deleting the image is the final OS check for an active mapping. A failure
  // here must leave the entire pack intact.
  if (image && !dispose(*image))
    return false;
  while (!tree.empty()) {
    if (tree.back().value && !dispose(tree.back())) {
      if (!recorded)
        recordPendingCleanup(stage);
      return false;
    }
    tree.pop_back();
  }
  return true;
}
} // namespace

namespace detail {
std::wstring workerStageSddl(PCWSTR appContainerSid) {
  // A token's default owner can be a group. Recovery accepts only the user
  // that created the stage, so use that same identity from the first write.
  alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
  DWORD required = 0;
  check(GetTokenInformation(GetCurrentProcessToken(), TokenUser, user, sizeof(user), &required),
        "Read worker stage owner");
  LocalMemory owner;
  check(ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER *>(user)->User.Sid,
                              reinterpret_cast<LPWSTR *>(&owner.value)),
        "Format worker stage owner");
  auto acl = std::wstring(L"O:") + static_cast<PCWSTR>(owner.value) +
             L"D:P(A;OICI;FA;;;OW)(A;OICI;FA;;;SY)";
  if (appContainerSid)
    acl += std::wstring(L"(A;OICI;GRGX;;;") + appContainerSid + L")";
  return acl;
}

void retryWorkerCleanup(const fs::path &temp, decltype(&DeleteAppContainerProfile) removeProfile) {
  // Only local drive paths. Hold the ancestors against rename/reparse swaps.
  if (!temp.is_absolute() || temp.root_name().native().size() != 2 ||
      GetDriveTypeW(temp.root_path().c_str()) != DRIVE_FIXED)
    return;
  std::deque<Handle> parents;
  auto current = temp.root_path();
  for (const auto &part : temp.lexically_normal().relative_path()) {
    if (part.empty())
      continue;
    current /= part;
    parents.emplace_back(CreateFileW(current.c_str(), FILE_READ_ATTRIBUTES,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                     NoFollow, nullptr));
    BY_HANDLE_FILE_INFORMATION info{};
    if (parents.back().value == INVALID_HANDLE_VALUE ||
        !GetFileInformationByHandle(parents.back().value, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
      return;
  }
  std::error_code ec;
  unsigned recordedAttempts = 0, legacyAttempts = 0;
  for (fs::directory_iterator it(extendedPath(current), ec), end; !ec && it != end; it.increment(ec)) {
    auto name = it->path().filename().wstring();
    const bool recorded = name.size() >= CleanupSuffix.size() &&
        name.compare(name.size() - CleanupSuffix.size(), CleanupSuffix.size(), CleanupSuffix) == 0;
    if (recorded)
      name.resize(name.size() - CleanupSuffix.size());
    auto identity = stageIdentity(name);
    const bool ordinary = identity.empty();
    if (ordinary)
      identity = stageIdentity(name, OrdinaryStagePrefix);
    // Ordinary stages are reclaimable only with an authenticated local marker
    // and their exact private owner-only ACL, never by a directory-name scan.
    if (identity.empty() || (ordinary && !recorded))
      continue;
    const auto stage = it->path().parent_path() / name;
    Handle marker;
    auto &attempts = recorded ? recordedAttempts : legacyAttempts;
    if (attempts >= CleanupBatch)
      continue;
    if (recorded) {
      marker.reset(CreateFileW(it->path().c_str(), GENERIC_READ | DELETE, 0, nullptr,
                               OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
      BY_HANDLE_FILE_INFORMATION attributes{};
      char record[sizeof(PendingExitRecord) + 1]{};
      DWORD bytes = 0;
      if (marker.value == INVALID_HANDLE_VALUE ||
          !GetFileInformationByHandle(marker.value, &attributes) || attributes.nNumberOfLinks != 1 ||
          (attributes.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ||
          !ReadFile(marker.value, record, sizeof(record), &bytes, nullptr) || !cleanupReady(record, bytes))
        continue;
    } else {
      // Never fall back to legacy rules for a live, malformed or inaccessible record.
      auto pending = stage;
      pending += CleanupSuffix;
      if (GetFileAttributesW(pending.c_str()) != INVALID_FILE_ATTRIBUTES ||
          GetLastError() != ERROR_FILE_NOT_FOUND)
        continue;
    }
    const auto profile = ordinary ? std::wstring{} : L"Action75.Wallpaper." + std::wstring(identity);
    if (!reclaimStage(stage, profile, recorded, attempts)) {
      if (recorded)
        requestCleanupScan();
      continue;
    }
    const auto result = ordinary ? S_OK : removeProfile(profile.c_str());
    if (!profileRemoved(result)) {
      if (!recorded)
        recordPendingCleanup(stage);
      requestCleanupScan();
      cleanupDiagnostic("retry pending profile", static_cast<DWORD>(result));
    } else if (recorded && !dispose(marker)) {
      cleanupDiagnostic("remove pending record", GetLastError());
    }
  }
  if (recordedAttempts >= CleanupBatch || legacyAttempts >= CleanupBatch)
    requestCleanupScan();
}
} // namespace detail

namespace {
bool cleanExitedWorker(const fs::path &stage, const wchar_t *profile) noexcept {
  try {
    // Ordinary extensions are deliberately allowed user-level file writes.
    // Never feed their staging tree to recursive path-based removal. Reuse
    // the cleanup scanner's owned/no-follow handle reclamation instead.
    const bool ordinary = !stage.empty() &&
        !stageIdentity(stage.filename().wstring(), OrdinaryStagePrefix).empty();
    const auto remove = [&]() -> DWORD {
      if (!ordinary)
        return removeStage(stage);
      unsigned attempts = 0;
      return reclaimStage(extendedPath(stage), {}, true, attempts) ? ERROR_SUCCESS : ERROR_ACCESS_DENIED;
    };
    DWORD removal = remove();
    constexpr DWORD delays[]{20, 50, 100};
    for (const auto delay : delays) {
      if (removal != ERROR_SHARING_VIOLATION && removal != ERROR_LOCK_VIOLATION &&
          removal != ERROR_ACCESS_DENIED && removal != ERROR_DIR_NOT_EMPTY)
        break;
      Sleep(delay);
      removal = remove();
    }
    const auto result = profile ? DeleteAppContainerProfile(profile) : S_OK;
    if (!removal && profileRemoved(result)) {
      if (!stage.empty()) {
        auto marker = extendedPath(stage);
        marker += CleanupSuffix;
        std::error_code error;
        fs::remove(marker, error);
        if (error)
          cleanupDiagnostic("remove completed cleanup record", error.value());
      }
      return true;
    }
    cleanupDiagnostic("clear exited Worker", removal ? removal : static_cast<DWORD>(result));
    requestCleanupScan();
    recordPendingCleanup(stage);
  } catch (...) {
    OutputDebugStringA("Action75 Worker cleanup: could not prepare cleanup paths\n");
  }
  return false;
}

struct DeferredWorkerCleanup {
  fs::path stage;
  std::wstring profile;
  Handle process;
  VerifiedExecutablePack stageProof;

  static void CALLBACK finish(PTP_CALLBACK_INSTANCE callback, void *context,
                              PTP_WAIT wait, TP_WAIT_RESULT result) noexcept {
    std::unique_ptr<DeferredWorkerCleanup> cleanup(static_cast<DeferredWorkerCleanup *>(context));
    SetThreadpoolWait(wait, nullptr, nullptr);
    CloseThreadpoolWait(wait);
    if (result != WAIT_OBJECT_0)
      return;
    CallbackMayRunLong(callback);
    cleanup->stageProof = {};
    cleanExitedWorker(cleanup->stage, cleanup->profile.empty() ? nullptr : cleanup->profile.c_str());
  }
};

void deferWorkerCleanup(Handle &process, fs::path &stage, std::wstring &profile,
                        VerifiedExecutablePack &stageProof) noexcept {
  try {
    // The next player can retry if this one exits before the callback runs.
    recordPendingCleanup(stage, process.value);
  } catch (...) {
    OutputDebugStringA("Action75 Worker cleanup: could not record running Worker\n");
  }
  std::unique_ptr<DeferredWorkerCleanup> cleanup(new (std::nothrow) DeferredWorkerCleanup);
  if (!cleanup)
    return;
  const auto wait = CreateThreadpoolWait(DeferredWorkerCleanup::finish, cleanup.get(), nullptr);
  if (!wait) {
    cleanupDiagnostic("schedule Worker cleanup", GetLastError());
    return;
  }
  cleanup->stage = std::move(stage);
  cleanup->profile = std::move(profile);
  cleanup->stageProof = std::move(stageProof);
  cleanup->process.value = std::exchange(process.value, nullptr);
  const auto handle = cleanup.release()->process.value;
  SetThreadpoolWait(wait, handle, nullptr);
}
// One trusted builtin process, weakly discoverable while a scene still owns it.
// Its primary stage/image and exact module proof stay pinned until process exit.
// Each scene owns a separate mapping/events/render target and an explicit done
// signal; retirement of the old scene does not destroy the active candidate.
struct BuiltinProcessLease {
  BuiltinReuseIdentity identity;
  BuiltinReuseEndpoint endpoint;
  Handle process, job;
  HDESK desktop = nullptr;
  fs::path primaryStage;
  VerifiedExecutablePack primaryProof;
  std::mutex mutex;
  unsigned scenes = 1;
  bool accepting = true;

  explicit BuiltinProcessLease(BuiltinReuseIdentity value) : identity(std::move(value)) {}
  bool reserve(const BuiltinReuseIdentity &requested) {
    std::lock_guard lock(mutex);
    if (!accepting || !endpoint.healthy() || !process.value ||
        WaitForSingleObject(process.value, 0) != WAIT_TIMEOUT || scenes >= MaxBuiltinScenes ||
        !sameBuiltinReuseIdentity(identity, requested)) return false;
    ++scenes;
    return true;
  }
  void retire(bool reusable = true) noexcept {
    std::lock_guard lock(mutex);
    accepting = accepting && reusable;
    if (scenes) --scenes;
  }
  void abort() noexcept {
    std::lock_guard lock(mutex);
    accepting = false;
    if (process.value && WaitForSingleObject(process.value, 0) == WAIT_TIMEOUT)
      TerminateProcess(process.value, 1);
  }
  ~BuiltinProcessLease() {
    if (process.value && WaitForSingleObject(process.value, 0) == WAIT_TIMEOUT) {
      endpoint.shutdown(process.value, 250);
      if (WaitForSingleObject(process.value, 250) != WAIT_OBJECT_0)
        TerminateProcess(process.value, 1);
    }
    job.reset();
    const bool exited = !process.value || WaitForSingleObject(process.value, 300) == WAIT_OBJECT_0;
    if (desktop && !CloseDesktop(desktop))
      cleanupDiagnostic("close builtin Worker desktop", GetLastError());
    if (exited) {
      primaryProof = {};
      if (!primaryStage.empty()) cleanExitedWorker(primaryStage, nullptr);
    } else if (!primaryStage.empty()) {
      std::wstring emptyProfile;
      deferWorkerCleanup(process, primaryStage, emptyProfile, primaryProof);
    }
  }
};
struct BuiltinPoolRegistry {
  std::mutex mutex;
  std::vector<std::weak_ptr<BuiltinProcessLease>> processes;
  std::shared_ptr<BuiltinProcessLease> reserve(const BuiltinReuseIdentity &identity) {
    std::lock_guard lock(mutex);
    for (auto i = processes.begin(); i != processes.end();) {
      auto process = i->lock();
      if (!process) { i = processes.erase(i); continue; }
      if (process->reserve(identity)) return process;
      ++i;
    }
    return {};
  }
  void publish(const std::shared_ptr<BuiltinProcessLease> &process) {
    std::lock_guard lock(mutex);
    processes.erase(std::remove_if(processes.begin(), processes.end(),
                                   [](const auto &entry) { return entry.expired(); }), processes.end());
    processes.push_back(process);
  }
};
BuiltinPoolRegistry &builtinPoolRegistry() {
  static BuiltinPoolRegistry registry;
  return registry;
}
// Player waits on one scene-exit handle. A shared scene can end without the
// process ending; process termination must still wake a static/idle scene.
class BuiltinSceneExit {
public:
  BuiltinSceneExit() = default;
  BuiltinSceneExit(const BuiltinSceneExit &) = delete;
  BuiltinSceneExit &operator=(const BuiltinSceneExit &) = delete;
  ~BuiltinSceneExit() { reset(); }
  bool initialize(HANDLE process, HANDLE done) noexcept {
    signal_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!signal_.value) return false;
    processWait_ = CreateThreadpoolWait(wake, signal_.value, nullptr);
    sceneWait_ = CreateThreadpoolWait(wake, signal_.value, nullptr);
    if (!processWait_ || !sceneWait_) { reset(); return false; }
    SetThreadpoolWait(processWait_, process, nullptr);
    SetThreadpoolWait(sceneWait_, done, nullptr);
    return true;
  }
  HANDLE get() const noexcept { return signal_.value; }
  void reset() noexcept {
    for (auto *wait : {processWait_, sceneWait_}) if (wait) {
      SetThreadpoolWait(wait, nullptr, nullptr);
      WaitForThreadpoolWaitCallbacks(wait, TRUE);
      CloseThreadpoolWait(wait);
    }
    processWait_ = sceneWait_ = nullptr;
    signal_.reset();
  }
private:
  static void CALLBACK wake(PTP_CALLBACK_INSTANCE, void *context, PTP_WAIT, TP_WAIT_RESULT result) noexcept {
    if (result == WAIT_OBJECT_0) SetEvent(static_cast<HANDLE>(context));
  }
  Handle signal_;
  PTP_WAIT processWait_ = nullptr, sceneWait_ = nullptr;
};

} // namespace
struct NativePluginSession::Impl {
  StageRetry retry;
  DWORD graceUsed = 0;
  fs::path stage;
  std::wstring profile;
  PSID sid = nullptr;
  VerifiedExecutablePack stageProof;
  ExecutableRoute executionRoute = ExecutableRoute::ExternalSandbox;
  bool compiledData = false;
  std::shared_ptr<BuiltinProcessLease> builtinProcess;
  BuiltinSceneExit builtinExit;
  Handle sceneDone;
  bool deviceReused = false;
  HDESK desktop = nullptr;
  Handle process, job, request, response, mapping, shared, sharedFence;
  std::shared_ptr<Dx12Output> composition;
  LUID workerAdapter{}; // The host's chosen adapter, not a later mailbox edit.
  bool validating = false;
  // The mailbox holds one request. Only a reply gives it back to the host.
  bool mailboxIdle = false;
  std::optional<Operation> pendingOperation;
  bool renderTimedOut = false;
  bool interactionSinceFrame = false;
  bool renderGraceUsed = false;
  static constexpr DWORD RenderGraceMs = 6000;
  bool renderGraceActive = false;
  ULONGLONG operationStarted = 0, lastFrame = 0, frameCount = 0;
  unsigned lastEventType = 0;
  bool initializationTimedOutInPlugin = false;
  OutputRetry outputRetry = OutputRetry::None;
  Handle workerFenceWake;
  UINT64 workerFenceWakeValue = 0;
  bool workerFenceWakeFailed = false;
  ComPtr<ID3D12Resource> surface12;
  ComPtr<ID3D12Fence> fence12;
  UINT64 handoff=0;
  // An acknowledged shared Render still owns the frame while either
  // the worker fence or the previous host submission is incomplete.
  std::optional<ULONGLONG> shared12ReadyAt;
  bool shared12WorkerReady = false;
  Mailbox *msg = nullptr;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<ID3D11Texture2D> surface;
  ComPtr<IDXGIKeyedMutex> mutex;
  // A Render reply releases the mailbox, but the keyed texture can still
  // be in flight. Keep ownership until its 1 -> 0 handoff is complete.
  std::optional<ULONGLONG> shared11ReadyAt;
  unsigned width = 0, height = 0;
  bool hasHitTest = true;
  std::string patch;
  void advanceEvent(bool interactive) {
    call(Operation::Event, 250, nullptr, 0, interactive);
    if (pendingOperation == Operation::Event)
      return;
    if (lastEventType == A75_KEY_DOWN || lastEventType == A75_POINTER_DOWN)
      interactionSinceFrame = true;
    patch.assign(msg->patch, strnlen_s(msg->patch, sizeof(msg->patch) - 1));
  }
  HANDLE exitSignal() const noexcept {
    return builtinProcess ? builtinExit.get() : process.value;
  }
  bool sceneAlive() const noexcept {
    return process.value && WaitForSingleObject(process.value, 0) == WAIT_TIMEOUT &&
      (!builtinProcess || WaitForSingleObject(sceneDone.value, 0) == WAIT_TIMEOUT);
  }
  void retireBuiltinScene() noexcept {
    // A cancellation may race a completed callback. Let a near-complete
    // scene return its mailbox before Exit, instead of killing the current
    // wallpaper along with a cancelled candidate. This bound is the same
    // normal teardown grace already used for single-scene workers.
    if (sceneAlive() && !mailboxIdle) {
      HANDLE waits[]{response.value, exitSignal()};
      mailboxIdle = WaitForMultipleObjects(2, waits, FALSE, 250) == WAIT_OBJECT_0;
    }
    if (sceneAlive() && mailboxIdle) {
      msg->operation = Operation::Exit;
      SetEvent(request.value);
      HANDLE waits[]{sceneDone.value, process.value};
      WaitForMultipleObjects(2, waits, FALSE, 250);
    }
    if (sceneAlive()) builtinProcess->abort();
    const bool ended = WaitForSingleObject(sceneDone.value, 0) == WAIT_OBJECT_0 ||
                      WaitForSingleObject(process.value, 300) == WAIT_OBJECT_0;
    builtinExit.reset();
    if (msg) { UnmapViewOfFile(msg); msg = nullptr; }
    bool reusable = ended;
    // The primary stage belongs to the process lease. Candidate stages contain
    // distinct resources; the worker signals done after the candidate proof
    // and all GPU state are released. Do not accumulate failed cleanup stages.
    if (!stage.empty()) {
      if (ended) {
        stageProof = {};
        reusable = cleanExitedWorker(stage, nullptr) && reusable;
      } else {
        deferWorkerCleanup(process, stage, profile, stageProof);
        reusable = false;
      }
    }
    builtinProcess->retire(reusable);
    builtinProcess.reset();
  }
  ~Impl() {
    if (builtinProcess) {
      retireBuiltinScene();
      return;
    }
    if (process.value) {
      if (mailboxIdle) {
        msg->operation = Operation::Exit;
        SetEvent(request.value);
      }
      // Never overwrite an unacknowledged operation on timeout/cancellation.
      // Only a responsive Worker gets the normal DLL teardown grace period.
      if (!mailboxIdle || WaitForSingleObject(process.value, 250) != WAIT_OBJECT_0)
        TerminateProcess(process.value, 1);
    }
    job.reset();
    const bool exited = !process.value || WaitForSingleObject(process.value, 300) == WAIT_OBJECT_0;
    if (desktop && !CloseDesktop(desktop))
      cleanupDiagnostic("close private Worker desktop", GetLastError());
    if (msg)
      UnmapViewOfFile(msg);
    if (exited) {
      stageProof = {};
      cleanExitedWorker(stage, sid ? profile.c_str() : nullptr);
    } else {
      // The ordinary Worker independently holds its own proof even if deferred
      // cleanup allocation fails; keep our stage locks until exit too.
      deferWorkerCleanup(process, stage, profile, stageProof);
    }
    if (sid)
      FreeSid(sid);
  }
  ULONGLONG workerStart = 0;
  std::string diagnosticSummary() const {
    static constexpr const char *names[] = {
      "MailboxMapped",
      "ComInitialize",
      "WaitingForRequest",
      "DxgiFactory",
      "FindAdapter",
      "LoadDll",
      "ResolvePluginApi",
      "D3D11Device",
      "D3D11SharedTexture",
      "D3D11RenderTarget",
      "D3D12Device",
      "D3D12Queue",
      "D3D12SwapChain",
      "D3D12SharedTexture",
      "D3D12SharedFence",
      "D3D12Commands",
      "PluginCreate",
      "InitializeReply",
      "RenderAcquire",
      "PluginRender",
      "RenderSubmit",
      "RenderGpuWait",
      "RenderPresent",
      "RenderReply",
      "PluginEvent",
      "PluginHitTest"
    };
    static_assert(std::size(names) == static_cast<size_t>(WorkerPhase::Count));
    if (!msg)
      return "mailbox=unavailable";
    const LONG phase = InterlockedCompareExchange(&msg->lastPhase, 0, 0);
    const auto phaseName = phase > 0 && phase <= static_cast<LONG>(std::size(names))
                            ? names[phase - 1] : "BeforeMailbox";
    std::ostringstream out;
    out << "worker_pid=" << GetProcessId(process.value)
        << " execution=" << (compiledData ? "data-ordinary" : executionRoute == ExecutableRoute::Builtin ? "builtin-ordinary" :
                                executionRoute == ExecutableRoute::OfficialOrdinary ? "official-ordinary" :
                                executionRoute == ExecutableRoute::ExternalOrdinary ? "external-ordinary" : "appcontainer")
        << " device_reused=" << deviceReused
        << " route=" << (composition ? "dx12-composition" : msg->abi == 2 ? "dx12-shared" : "dx11-shared")
        << " size=" << msg->width << 'x' << msg->height
        << " adapter_luid=" << std::hex << static_cast<DWORD>(msg->adapter.HighPart)
        << ':' << msg->adapter.LowPart << std::dec
        << " last_phase=" << phaseName
        << " frame_replies=" << frameCount
        << " last_event_type=" << lastEventType;
    if (lastFrame)
      out << " last_frame_ago_ms=" << GetTickCount64() - lastFrame;
    if (renderGraceUsed)
      out << " render_grace_ms=" << RenderGraceMs << " render_grace_active=" << renderGraceActive;
    if (WaitForSingleObject(process.value, 0) == WAIT_OBJECT_0) {
      DWORD code;
      if (GetExitCodeProcess(process.value, &code))
        out << " worker_exit=0x" << std::hex << code << std::dec
            << " device_removed=" << InterlockedCompareExchange(&msg->compositionDeviceRemoved, 0, 0);
    }
    if (retry.retries)
      out << " stage_retries=" << retry.retries << " stage_wait_ms=" << retry.waited
          << " last_busy_source=" << retry.lastFile << " last_busy_op=" << retry.lastOperation
          << " last_busy_offset=" << retry.lastOffset;
    if (graceUsed)
      out << " init_grace_ms=" << graceUsed;
    if (workerStart) {
      const auto now = GetTickCount64();
      FILETIME created{}, exited{}, kernel{}, user{};
      if (GetProcessTimes(process.value, &created, &exited, &kernel, &user)) {
        const auto ticks = [](FILETIME time) {
          return (uint64_t{time.dwHighDateTime} << 32) | time.dwLowDateTime;
        };
        out << " worker_cpu_ms=" << (ticks(kernel) + ticks(user)) / 10000;
      }
      out << " worker_age_ms=" << now - workerStart << " phases_ms=[";
      const char *separator = "";
      for (size_t index = 0; index < std::size(names); ++index) {
        const auto tick = static_cast<ULONGLONG>(
            InterlockedCompareExchange64(&msg->phaseTicks[index], 0, 0));
        if (tick && tick >= workerStart) {
          out << separator << names[index] << ':' << tick - workerStart;
          separator = ",";
        }
      }
      out << ']';
      if (msg->abi == 2) {
        constexpr const char *initNames[] = {"Pipeline", "AssetDecode", "UploadPrepare", "GpuResources", "GpuWait"};
        static_assert(std::size(initNames) == A75_INIT12_PHASE_COUNT);
        bool traced = false;
        for (size_t i = 0; i < std::size(initNames); ++i) {
          auto &timing = msg->initTimings[i];
          const auto start = InterlockedCompareExchange64(&timing.started, 0, 0);
          const auto calls = InterlockedCompareExchange(&timing.calls, 0, 0);
          if (!start && !calls)
            continue;
          out << (traced ? "," : " init_detail=[") << initNames[i] << ":calls=" << calls
              << "/total_us=" << InterlockedCompareExchange64(&timing.elapsed, 0, 0)
              << "/max_us=" << InterlockedCompareExchange64(&timing.longest, 0, 0);
          if (start > 0)
            out << "/in_progress_us=" << diagnosticMicroseconds() - start;
          traced = true;
        }
        if (traced)
          out << ']';
        else
          out << " init_detail=unavailable";
      }
    }
    return out.str();
  }
  // Give late plugin entry or a pipeline build one extra interval, but
  // never extend a stalled GPU fence wait or a device creation timeout.
  bool slowPluginStart(ULONGLONG started) const {
    constexpr auto phase = static_cast<LONG>(WorkerPhase::PluginCreate);
    if (InterlockedCompareExchange(&msg->lastPhase, 0, 0) != phase + 1 ||
        InterlockedCompareExchange64(&msg->initTimings[A75_INIT12_GPU_WAIT].started, 0, 0))
      return false;
    const auto entered = static_cast<ULONGLONG>(InterlockedCompareExchange64(&msg->phaseTicks[phase], 0, 0));
    return (entered >= started + 1000 && entered <= GetTickCount64()) ||
           InterlockedCompareExchange64(&msg->initTimings[A75_INIT12_PIPELINE].started, 0, 0) != 0;
  }
  void call(Operation operation, DWORD timeout, HANDLE cancel = nullptr, DWORD initGraceMs = 0,
            bool interactive = false) {
    checkCancellation(cancel);
    // Preserve the existing callback budgets for composition, including
    // the final idle-frame preview copy and a possible prior queue wait.
    if (composition && (operation == Operation::Event || operation == Operation::HitTest ||
                        operation == Operation::Render)) {
      // A callback first waits for the prior submission. Validation also waits for its new frame.
      timeout += FrameCompletionTimeoutMs;
      if (operation == Operation::Render && validating)
        timeout += FrameCompletionTimeoutMs;
    }
    if (pendingOperation && (!interactive || *pendingOperation != operation))
      throw std::runtime_error("Wallpaper mailbox operation mismatch");
    const auto started = pendingOperation ? operationStarted : GetTickCount64();
    if (!pendingOperation) {
      msg->operation = operation;
      msg->diagnostic[0] = 0;
      msg->status = E_PENDING;
      mailboxIdle = false;
      if (interactive)
        operationStarted = started;
      check(SetEvent(request.value), "Signal wallpaper worker");
    }
    HANDLE wait[] = {response.value, exitSignal(), cancel};
    // Avoid holding the window/input thread while a shader or asset is loaded.
    // Subsequent ticks only poll. The deadline always refers to the first send.
    const DWORD slice = interactive ? (pendingOperation ? 0 : 8) : timeout;
    // The player may already have consumed this auto-reset response in
    // its message wait. Keep the normal status/error and timeout handling.
    DWORD result = pendingOperation && mailboxIdle ? WAIT_OBJECT_0
        : WaitForMultipleObjects(cancel ? 3 : 2, wait, FALSE, slice);
    if (interactive && result == WAIT_TIMEOUT) {
      const auto elapsed = GetTickCount64() - started;
      if (composition && operation == Operation::Render && elapsed >= timeout && interactionSinceFrame && !renderGraceUsed &&
          InterlockedCompareExchange(&msg->lastPhase, 0, 0) == static_cast<LONG>(WorkerPhase::PluginRender) + 1 &&
          !InterlockedCompareExchange(&msg->compositionDeviceRemoved, 0, 0)) {
        // Some plugins build pipelines on first input, long after startup.
        // One allowance per session, never for a GPU wait or an idle hang.
        renderGraceUsed = true;
        renderGraceActive = true;
      }
      if (operation == Operation::Render && renderGraceActive)
        timeout += RenderGraceMs;
      if (elapsed < timeout) {
        pendingOperation = operation;
        return;
      }
    }
    pendingOperation.reset();
    if (result == WAIT_TIMEOUT && initGraceMs && operation == Operation::Initialize &&
        slowPluginStart(started)) {
      graceUsed = initGraceMs;
      timeout += graceUsed;
      result = WaitForMultipleObjects(cancel ? 3 : 2, wait, FALSE, graceUsed);
    }
    mailboxIdle = result == WAIT_OBJECT_0;
    if (mailboxIdle && SUCCEEDED(msg->status)) {
      if (operation == Operation::Render) {
        lastFrame = GetTickCount64();
        ++frameCount;
        interactionSinceFrame = false;
        renderGraceActive = false;
      }
      return;
    }
    const DWORD waitError = result == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
    constexpr const char *operations[] = {"Initialize", "Event", "Render", "HitTest", "Exit"};
    std::ostringstream detail;
    renderTimedOut = operation == Operation::Render &&
        (result == WAIT_TIMEOUT || (mailboxIdle && msg->status == DXGI_ERROR_WAIT_TIMEOUT));
    if (result == WAIT_TIMEOUT) {
      initializationTimedOutInPlugin = operation == Operation::Initialize &&
          InterlockedCompareExchange(&msg->lastPhase, 0, 0) == static_cast<LONG>(WorkerPhase::PluginCreate) + 1;
      detail << "Wallpaper worker timed out";
    } else if (result == WAIT_OBJECT_0 + 1) {
      DWORD code = 0;
      if (builtinProcess && WaitForSingleObject(sceneDone.value, 0) == WAIT_OBJECT_0)
        code = msg->sceneExitCode;
      else GetExitCodeProcess(process.value, &code);
      detail << "Wallpaper worker exited (" << code << ')';
    } else if (result == WAIT_OBJECT_0 + 2) {
      detail << "Wallpaper selection cancelled";
    } else if (result == WAIT_OBJECT_0) {
      // Output fallback is justified by a completed route-specific failure,
      // not an exception string, a timeout, a crashed worker or an unrelated
      // phase. Both routes require the same AppContainer and D3D12 device.
      const auto phase = InterlockedCompareExchange(&msg->lastPhase, 0, 0);
      const auto at = [phase](WorkerPhase expected) {
        return phase == static_cast<LONG>(expected) + 1;
      };
      const bool deviceLost = InterlockedCompareExchange(&msg->compositionDeviceRemoved, 0, 0) ||
          msg->status == DXGI_ERROR_DEVICE_REMOVED || msg->status == DXGI_ERROR_DEVICE_HUNG ||
          msg->status == DXGI_ERROR_DEVICE_RESET || msg->status == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
      if (composition && !deviceLost && operation == Operation::Initialize &&
          msg->status == DXGI_ERROR_UNSUPPORTED && at(WorkerPhase::D3D12Device))
        outputRetry = OutputRetry::AlternateAdapter;
      detail << std::string(msg->diagnostic, strnlen_s(msg->diagnostic, sizeof(msg->diagnostic)));
    } else {
      detail << "Wallpaper worker wait failed (Win32 " << waitError << ')';
    }
    detail << "; operation=" << operations[static_cast<unsigned>(operation)]
           << " waited_ms=" << GetTickCount64() - started << " deadline_ms=" << timeout;
    if (composition && (operation == Operation::Initialize || operation == Operation::Render))
      detail << " retry_route=" << (outputRetry == OutputRetry::Shared ? "shared" :
          outputRetry == OutputRetry::AlternateAdapter ? "alternate-adapter" : "none");
    detail << ' ' << diagnosticSummary();
    auto message = detail.str();
#ifdef ACTION75_WORKER_HANG_DIAGNOSTICS
    if (result == WAIT_TIMEOUT && (operation == Operation::Initialize || operation == Operation::Render ||
                                   operation == Operation::Event)) {
      const auto dump = captureWorkerTimeout(process.value, operations[static_cast<unsigned>(operation)], message);
      message += " worker_dump=" + dump;
    }
#endif
    throw std::runtime_error(message);
  }
  void launch(ID3D11Device *device, ID3D12Device *device12, const fs::path &packPath, const fs::path &module,
              unsigned width, unsigned height, const std::string &json,
              LUID compositionAdapter = {}, HANDLE compositionSurface = nullptr,
              bool premultipliedAlpha = false, DWORD initializeTimeout = 5000,
              HANDLE cancel = nullptr, DWORD initGraceMs = 0,
              const ExecutableLaunchPolicy &policy = {}, bool dataOnly = false,
              ID3D12Device **cancelledDevice = nullptr, ID3D12CommandQueue *previousQueue = nullptr) {
    checkCancellation(cancel);
    const fs::path root = fs::absolute(packPath).lexically_normal();
    compiledData = dataOnly;
    if (compiledData && (!device || device12 || compositionSurface || !module.empty()))
      throw std::runtime_error("Invalid compiled data render target");
    const fs::path relative = compiledData ? fs::path{} :
        (module.is_absolute() ? nativeAbsolutePath(module).lexically_relative(nativeAbsolutePath(root)) : module).lexically_normal();
    if (!compiledData && (relative.empty() || relative.has_root_path() || *relative.begin() == L".." ||
        relative.native().find(L':') != std::wstring::npos ||
        _wcsicmp(relative.extension().c_str(), L".dll") != 0))
      throw std::runtime_error("Invalid wallpaper DLL path");
    if (width == 0 || height == 0 || width > 16384 || height > 16384)
      throw std::runtime_error("Invalid wallpaper render target");
    if (!device && !device12 && !compositionSurface) {
      outputRetry = OutputRetry::Shared;
      throw std::runtime_error("Invalid wallpaper render target");
    }
    if (GetSystemMetrics(SM_SHUTTINGDOWN))
      throw std::runtime_error("Windows session is shutting down; worker launch cancelled");
    const auto temp = fs::temp_directory_path();
    auto due = nextCleanupScan.load(std::memory_order_relaxed);
    if (due <= GetTickCount64() &&
        nextCleanupScan.compare_exchange_strong(due, MAXULONGLONG, std::memory_order_relaxed)) {
      try {
        detail::retryWorkerCleanup(temp, DeleteAppContainerProfile);
      } catch (...) {
        requestCleanupScan();
        OutputDebugStringA("Action75 Worker cleanup: could not scan pending records\n");
      }
    }
    checkCancellation(cancel);
    if (!compiledData && policy.route == ExecutableRoute::NeedsDecision)
      throw std::runtime_error("Wallpaper execution decision required");
    if (!compiledData && policy.route == ExecutableRoute::Reject)
      throw std::runtime_error("Wallpaper executable identity rejected");
    // The route is authorized by the host's exact-revision policy. A native
    // caller cannot reach ordinary launch by providing a missing/forged digest.
    executionRoute = compiledData ? ExecutableRoute::DataOnly : policy.route;
    const bool ordinary = compiledData || executionRoute == ExecutableRoute::Builtin ||
                          executionRoute == ExecutableRoute::OfficialOrdinary ||
                          executionRoute == ExecutableRoute::ExternalOrdinary;
    if (!ordinary && executionRoute != ExecutableRoute::ExternalSandbox)
      throw std::runtime_error("Unknown wallpaper execution route");
    VerifiedExecutablePack sourceProof;
    if (!compiledData && (ordinary || !policy.digest.empty())) {
      sourceProof = inspectExecutablePack(root, relative);
      if (!sourceProof || policy.digest.empty() || sourceProof.digest() != policy.digest ||
          (executionRoute == ExecutableRoute::Builtin && !sourceProof.isBuiltin()) ||
          (executionRoute == ExecutableRoute::OfficialOrdinary &&
           (!sourceProof.isOfficial() || sourceProof.isBuiltin())))
        throw std::runtime_error("Wallpaper executable identity changed; execution decision required");
    }
    if (ordinary && !detail::processHasOrdinaryRenderToken(GetCurrentProcess()))
      throw std::runtime_error("Ordinary wallpaper rendering requires a medium, non-elevated player");
    auto identity = idString();
    LocalMemory sidText, descriptor;
    if (!ordinary) {
      profile = L"Action75.Wallpaper." + identity;
      const HRESULT created = CreateAppContainerProfile(profile.c_str(), L"Action75 Wallpaper",
                                                        L"Isolated wallpaper session", nullptr, 0, &sid);
      checkHr(created, "Create wallpaper AppContainer");
      check(ConvertSidToStringSidW(sid, reinterpret_cast<LPWSTR *>(&sidText.value)),
            "Read worker SID");
    }
    const auto acl = detail::workerStageSddl(static_cast<PCWSTR>(sidText.value));
    check(ConvertStringSecurityDescriptorToSecurityDescriptorW(
              acl.c_str(), SDDL_REVISION_1,
              reinterpret_cast<PSECURITY_DESCRIPTOR *>(&descriptor.value), nullptr),
          "Create worker ACL");
    SECURITY_ATTRIBUTES stageAccess{sizeof(stageAccess), descriptor.value, FALSE};
    auto newStage = temp / (std::wstring(ordinary ? OrdinaryStagePrefix : StagePrefix) + identity);
    check(CreateDirectoryW(newStage.c_str(), &stageAccess), "Create private worker directory");
    stage = std::move(newStage);
    // Keep the marker open without delete sharing while copying. A killed host
    // leaves a reclaimable partial stage even if the worker was never created.
    Handle lease;
    recordPendingCleanup(stage, nullptr, &lease);
    const auto pack = compiledData ? extendedPath(root) : stage / L"pack";
    if (!compiledData) copyPack(extendedPath(root), extendedPath(pack), cancel, retry);
    checkCancellation(cancel);
    if (sourceProof) {
      // Re-verify staged bytes, not just the source or user-supplied manifest.
      stageProof = inspectExecutablePack(pack, relative);
      if (!stageProof || stageProof.digest() != policy.digest ||
          stageProof.isBuiltin() != sourceProof.isBuiltin() ||
          stageProof.isOfficial() != sourceProof.isOfficial())
        throw std::runtime_error("Staged wallpaper executable identity changed");
      sourceProof = {};
    }
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    request.reset(CreateEventW(&inherit, FALSE, FALSE, nullptr));
    response.reset(CreateEventW(&inherit, FALSE, FALSE, nullptr));
    mapping.reset(CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE, 0,
                                     sizeof(Mailbox), nullptr));
    check(request.value && response.value && mapping.value, "Allocate worker IPC");
    msg = static_cast<Mailbox *>(
        MapViewOfFile(mapping.value, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Mailbox)));
    check(msg != nullptr, "Map worker IPC");
    if (compositionSurface) {
      // Create the visible-capable chain here in the host. Neither the
      // surface handle nor any swap-chain buffer crosses the process boundary.
      composition = std::make_shared<Dx12Output>();
      std::string error;
      const auto setup = composition->initializeCompositionChain(
          compositionAdapter, compositionSurface, width, height, premultipliedAlpha, error, previousQueue);
      if (setup != Dx12Output::Setup::Ready) {
        if (setup == Dx12Output::Setup::UnsupportedAdapter)
          outputRetry = OutputRetry::AlternateAdapter;
        else if (setup == Dx12Output::Setup::SurfaceFailure)
          outputRetry = OutputRetry::Shared;
        throw std::runtime_error(error);
      }
      device12 = composition->device();
      // Preserve only the process-local device when cancellation overtakes
      // creation. No shared texture, fence, worker or visible binding exists.
      checkCancellation(cancel, device12, cancelledDevice);
    }
    msg->abi = device12 ? 2 : 1;
    if (device12) {
      msg->adapter = workerAdapter = device12->GetAdapterLuid();
      D3D12_RESOURCE_DESC d{};
      d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
      d.Width = width;
      d.Height = height;
      d.MipLevels = d.DepthOrArraySize = 1;
      d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      d.SampleDesc.Count = 1;
      d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
      D3D12_HEAP_PROPERTIES memory{};
      memory.Type = D3D12_HEAP_TYPE_DEFAULT;
      memory.CreationNodeMask = memory.VisibleNodeMask = 1;
      checkHr(device12->CreateCommittedResource(&memory, D3D12_HEAP_FLAG_SHARED, &d,
                                                D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                IID_PPV_ARGS(&surface12)),
              "Create shared D3D12 texture");
      checkHr(device12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence12)),
              "Create wallpaper handoff fence");
      checkHr(device12->CreateSharedHandle(surface12.Get(), &inherit, GENERIC_ALL, nullptr,
                                           &shared.value),
              "Share D3D12 texture");
      checkHr(device12->CreateSharedHandle(fence12.Get(), &inherit, GENERIC_ALL, nullptr,
                                           &sharedFence.value),
              "Share D3D12 fence");
    } else {
      ComPtr<IDXGIDevice> dxgi;
      ComPtr<IDXGIAdapter> adapter;
      checkHr(device->QueryInterface(IID_PPV_ARGS(&dxgi)), "Get graphics device");
      checkHr(dxgi->GetAdapter(&adapter), "Get graphics adapter");
      DXGI_ADAPTER_DESC desc{};
      checkHr(adapter->GetDesc(&desc), "Get adapter identity");
      msg->adapter = desc.AdapterLuid;
      D3D11_TEXTURE2D_DESC texture{};
      texture.Width = width;
      texture.Height = height;
      texture.MipLevels = 1;
      texture.ArraySize = 1;
      texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      texture.SampleDesc.Count = 1;
      texture.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
      texture.MiscFlags =
          D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
      checkHr(device->CreateTexture2D(&texture, nullptr, &surface),
              "Create shared wallpaper texture");
      ComPtr<IDXGIResource1> resource;
      checkHr(surface.As(&resource), "Get shared wallpaper resource");
      checkHr(surface.As(&mutex), "Get wallpaper texture mutex");
      checkHr(resource->CreateSharedHandle(&inherit,
                                           DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                           nullptr, &shared.value),
              "Share wallpaper texture");
      device->GetImmediateContext(&context);
    }
    checkCancellation(cancel);
    msg->width = width;
    msg->height = height;
    textField(msg->settings, sizeof(msg->settings), json.c_str());
    const bool reusable = policy.reuseBuiltin && executionRoute == ExecutableRoute::Builtin &&
        msg->abi == ACTION75_WALLPAPER_ABI12 && stageProof && stageProof.isBuiltin() &&
        isReviewedAtlasVariant(stageProof.id());
    std::shared_ptr<BuiltinProcessLease> freshBuiltin;
    if (reusable) {
      const BuiltinReuseIdentity key{msg->adapter, std::string(stageProof.moduleName()),
                                     std::string(stageProof.moduleDigest())};
      sceneDone.reset(CreateEventW(&inherit, TRUE, FALSE, nullptr));
      check(sceneDone.value != nullptr, "Create builtin scene completion event");
      if (auto existing = builtinPoolRegistry().reserve(key)) {
        try {
          checkCancellation(cancel);
          check(DuplicateHandle(GetCurrentProcess(), existing->process.value, GetCurrentProcess(),
                                &process.value, 0, FALSE, DUPLICATE_SAME_ACCESS), "Retain builtin worker process");
          check(builtinExit.initialize(process.value, sceneDone.value), "Watch builtin scene exit");
          recordPendingCleanup(stage, process.value, &lease);
          // Registration is bounded and happens in the existing preparation
          // thread, not the player window loop. Finish the handoff before
          // observing cancellation so a remote handle is never orphaned.
          const std::array<HANDLE, 6> channels{mapping.value, request.value, response.value,
                                              shared.value, sharedFence.value, sceneDone.value};
          const auto hr = existing->endpoint.attach(process.value, channels, pack,
              extendedPath(pack / relative), stageProof.digest(), msg->adapter,
              (std::min)(initializeTimeout, DWORD(5000)));
          if (FAILED(hr)) {
            if (!existing->endpoint.healthy()) existing->abort();
            checkHr(hr, "Register verified builtin candidate");
          }
          builtinProcess = existing;
          mailboxIdle = true; // a registered channel has not dispatched Initialize yet
          lease.reset();
          workerStart = GetTickCount64();
          checkCancellation(cancel);
          call(Operation::Initialize, initializeTimeout, cancel, initGraceMs);
          this->width = width;
          this->height = height;
          hasHitTest = msg->hit >= 0;
          deviceReused = msg->deviceReused != 0;
          return;
        } catch (...) {
          if (!builtinProcess) {
            builtinExit.reset();
            process.reset();
            existing->retire(false); // an attach rejection retires optional reuse for this process
          }
          throw;
        }
      }
      freshBuiltin = std::make_shared<BuiltinProcessLease>(key);
      check(freshBuiltin->endpoint.initialize(), "Allocate builtin worker control channel");
    }
    const auto exe = stage / (compiledData ? L"Action75DataWorker.exe" : L"Action75WallpaperWorker.exe");
    copyNewFile(fs::path(hostFile()).parent_path() / exe.filename(), exe, cancel, retry, fs::path("host") / exe.filename());
    // Pin the staged executable against write/delete until CreateProcess
    // establishes its image section. It is not sourced from the pack.
    Handle imagePin;
    if (ordinary) {
      imagePin.reset(CreateFileW(exe.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
      BY_HANDLE_FILE_INFORMATION imageInfo{};
      check(imagePin.value != INVALID_HANDLE_VALUE &&
            GetFileInformationByHandle(imagePin.value, &imageInfo) &&
            !(imageInfo.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) &&
            imageInfo.nNumberOfLinks == 1, "Pin ordinary worker image");
    }
    job.reset(CreateJobObjectW(nullptr, nullptr));
    check(job.value != nullptr, "Create worker job");
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_ACTIVE_PROCESS |
                                              JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
                                              JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    limits.BasicLimitInformation.ActiveProcessLimit = 1;
    limits.ProcessMemoryLimit = 768ull << 20;
    check(SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits,
                                  sizeof(limits)),
          "Limit worker job");
    JOBOBJECT_BASIC_UI_RESTRICTIONS ui{};
    ui.UIRestrictionsClass = JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_HANDLES |
                             JOB_OBJECT_UILIMIT_READCLIPBOARD | JOB_OBJECT_UILIMIT_WRITECLIPBOARD |
                             JOB_OBJECT_UILIMIT_GLOBALATOMS | JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS |
                             JOB_OBJECT_UILIMIT_DISPLAYSETTINGS | JOB_OBJECT_UILIMIT_EXITWINDOWS;
    check(SetInformationJobObject(job.value, JobObjectBasicUIRestrictions, &ui, sizeof(ui)),
          "Limit worker desktop access");
    // A private, never-switched desktop also keeps user input and visible windows
    // away from the plugin while allowing graphics drivers to create hidden windows.
    std::wstring desktopName = L"Action75Worker-" + identity;
    std::wstring desktopAcl = L"D:P(A;;GA;;;OW)(A;;GA;;;SY)";
    if (!ordinary)
      desktopAcl += L"(A;;0xC7;;;" + std::wstring(static_cast<wchar_t *>(sidText.value)) + L")";
    LocalMemory desktopDescriptor;
    check(ConvertStringSecurityDescriptorToSecurityDescriptorW(
              desktopAcl.c_str(), SDDL_REVISION_1,
              reinterpret_cast<PSECURITY_DESCRIPTOR *>(&desktopDescriptor.value), nullptr),
          "Create desktop ACL");
    SECURITY_ATTRIBUTES desktopAccess{sizeof(desktopAccess), desktopDescriptor.value, FALSE};
    desktop = CreateDesktopW(desktopName.c_str(), nullptr, nullptr, 0, GENERIC_ALL, &desktopAccess);
    if (!desktop && GetLastError() == ERROR_DLL_INIT_FAILED_LOGOFF)
      throw std::runtime_error("Create private worker desktop (Win32 624): window station shutting down");
    check(desktop != nullptr, "Create private worker desktop");
    SECURITY_CAPABILITIES capabilities{sid, nullptr, 0, 0};
    std::vector<HANDLE> handles{mapping.value, request.value, response.value, shared.value};
    if (sharedFence.value) handles.push_back(sharedFence.value);
    if (freshBuiltin) {
      const auto control = freshBuiltin->endpoint.inherited();
      handles.insert(handles.end(), control.begin(), control.end());
      handles.push_back(sceneDone.value);
    }
    Attributes attributes(ordinary);
    // Join atomically, so a host killed immediately after CreateProcess cannot
    // strand a suspended process with the image and its private desktop pinned.
    check(UpdateProcThreadAttribute(attributes.list, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
                                    &job.value, sizeof(job.value), nullptr, nullptr),
          "Configure worker job");
    if (!ordinary)
      check(UpdateProcThreadAttribute(attributes.list, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES,
                                      &capabilities, sizeof(capabilities), nullptr, nullptr),
            "Configure worker AppContainer");
    check(UpdateProcThreadAttribute(attributes.list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles.data(),
                                    handles.size()*sizeof(HANDLE), nullptr, nullptr),
          "Limit inherited handles");
    std::wostringstream cmd;
    cmd << L'"' << exe.native() << L'"';
    for (const auto h : {mapping.value, request.value, response.value, shared.value})
      cmd << L' ' << reinterpret_cast<uintptr_t>(h);
    cmd << L" \"" << pack.native() << L"\"";
    if (!compiledData) cmd << L" \"" << extendedPath(pack / relative).native() << L"\"";
    if (sharedFence.value) cmd << L' ' << reinterpret_cast<uintptr_t>(sharedFence.value);
    if (ordinary && !compiledData) {
      cmd << (executionRoute == ExecutableRoute::Builtin ? L" --builtin-official " :
              executionRoute == ExecutableRoute::OfficialOrdinary ? L" --official-ordinary " :
              L" --authorized-ordinary ");
      // Digest comes from inspected, pinned staged bytes, never the manifest.
      const auto digest = stageProof.digest();
      cmd << std::wstring(digest.begin(), digest.end());
    }
    if (freshBuiltin) {
      cmd << L" --builtin-reuse";
      for (auto value : freshBuiltin->endpoint.inherited()) cmd << L' ' << reinterpret_cast<uintptr_t>(value);
      cmd << L' ' << reinterpret_cast<uintptr_t>(sceneDone.value);
    }
    auto command = cmd.str();
    // AppContainer setup needs the profile paths. Never pass user-defined
    // environment entries (API tokens, agent sockets, etc.) into an author DLL.
    std::wstring env;
    for (const auto name :
         {L"ALLUSERSPROFILE", L"APPDATA", L"LOCALAPPDATA", L"ProgramData", L"SystemDrive",
          L"SystemRoot", L"TEMP", L"TMP", L"USERPROFILE", L"windir"}) {
      DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
      if (!needed)
        continue;
      std::wstring value(needed, 0);
      DWORD n = GetEnvironmentVariableW(name, value.data(), needed);
      if (!n || n >= needed)
        continue;
      env.append(name).append(L"=").append(value.data(), n).push_back(0);
    }
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.lpDesktop = desktopName.data();
    startup.lpAttributeList = attributes.list;
    PROCESS_INFORMATION info{};
    checkCancellation(cancel);
    check(CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE,
                         CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW |
                             CREATE_UNICODE_ENVIRONMENT,
                         env.data(), stage.c_str(), &startup.StartupInfo, &info),
          ordinary ? "Launch ordinary wallpaper worker" : "Launch wallpaper AppContainer");
    process.reset(info.hProcess);
    Handle thread(info.hThread);
    // Check the actual suspended child, not just requested process attributes.
    // Never resume on a token/Job mismatch, and never retry with weaker security.
    if (!detail::processInRenderJob(process.value, job.value) ||
        (ordinary ? !detail::processHasOrdinaryRenderToken(process.value) :
                    !detail::processIsAppContainer(process.value)))
      throw std::runtime_error("Wallpaper worker token or job did not match authorized route");
    imagePin.reset();
    for (auto handle : handles)
      check(SetHandleInformation(handle, HANDLE_FLAG_INHERIT, 0), "Seal inherited handle");
    // Transfer the record to the actual worker before releasing the lease.
    recordPendingCleanup(stage, process.value, &lease);
    lease.reset();
    msg->width = width;
    msg->height = height;
    textField(msg->settings, sizeof(msg->settings), json.c_str());
    if (freshBuiltin) {
      check(DuplicateHandle(GetCurrentProcess(), process.value, GetCurrentProcess(),
                            &freshBuiltin->process.value, 0, FALSE, DUPLICATE_SAME_ACCESS), "Own builtin worker process");
      freshBuiltin->job.value = std::exchange(job.value, nullptr);
      freshBuiltin->desktop = std::exchange(desktop, nullptr);
      freshBuiltin->primaryStage = std::move(stage);
      stage.clear();
      freshBuiltin->primaryProof = std::move(stageProof);
      builtinProcess = freshBuiltin;
      check(builtinExit.initialize(process.value, sceneDone.value), "Watch initial builtin scene exit");
    }
    workerStart = GetTickCount64();
    check(ResumeThread(thread.value) != static_cast<DWORD>(-1), "Start wallpaper worker");
    call(Operation::Initialize, initializeTimeout, cancel, initGraceMs);
    this->width = width;
    this->height = height;
    hasHitTest = msg->hit >= 0;
    deviceReused = msg->deviceReused != 0;
    if (freshBuiltin) {
      try { builtinPoolRegistry().publish(freshBuiltin); } catch (...) {
        // The already verified scene remains usable if the optional reuse
        // registry cannot allocate; normal teardown still owns its Job.
      }
    }
  }
};
NativePluginSession::NativePluginSession() = default;
NativePluginSession::~NativePluginSession() = default;
bool NativePluginSession::active() const noexcept {
  return impl_ && impl_->sceneAlive();
}
unsigned NativePluginSession::renderAbi() const noexcept {
  return active() ? (impl_->surface12 ? 2u : 1u) : 0u;
}
void NativePluginSession::stop() noexcept {
  // Recovery still needs the Worker's device-loss report after the mailbox is unmapped.
  if (impl_) {
    stoppedRemoval_ = deviceRemoval();
    renderTimedOut_ = impl_->renderTimedOut;
  }
  impl_.reset();
}
std::string NativePluginSession::diagnosticSummary() const {
  return impl_ ? impl_->diagnosticSummary() : "worker=inactive";
}
DWORD NativePluginSession::workerPid() const noexcept {
  return impl_ ? GetProcessId(impl_->process.value) : 0;
}
bool NativePluginSession::builtinDeviceReused() const noexcept {
  return active() && impl_->deviceReused;
}
bool NativePluginSession::requestBuiltinMemorySample() noexcept {
  if (!active() || impl_->executionRoute != ExecutableRoute::Builtin || mailboxPending()) return false;
  impl_->msg->builtinMemorySampleReady = 0;
  impl_->msg->builtinMemorySampleRequested = 1;
  return true;
}
std::optional<NativePluginSession::BuiltinMemorySample> NativePluginSession::builtinMemorySample() const noexcept {
  if (!active() || mailboxPending() || !impl_->msg->builtinMemorySampleReady) return std::nullopt;
  return BuiltinMemorySample{impl_->msg->builtinWorkerLocalBytes, impl_->msg->builtinWorkerNonLocalBytes,
                             impl_->msg->builtinWorkerBudget};
}
const char *NativePluginSession::executionMode() const noexcept {
  if (!active()) return "none";
  if (impl_->compiledData) return "data-ordinary";
  if (impl_->executionRoute == ExecutableRoute::Builtin) return "builtin";
  if (impl_->executionRoute == ExecutableRoute::OfficialOrdinary) return "official";
  if (impl_->executionRoute == ExecutableRoute::ExternalOrdinary) return "ordinary";
  return "sandbox";
}
std::optional<NativePluginSession::DataMetrics> NativePluginSession::dataMetrics() const noexcept {
  if(!impl_||!impl_->compiledData||!impl_->msg||!active())return std::nullopt;
  auto* m=impl_->msg;
  auto read=[](volatile LONG& v){return static_cast<unsigned>(InterlockedCompareExchange(&v,0,0));};
  return DataMetrics{read(m->dataEffects),read(m->dataParticles),read(m->dataEvicted),
                     read(m->dataAtlas),read(m->dataBackgroundCopy)!=0};
}
HANDLE NativePluginSession::exitHandle() const noexcept {
    return impl_ ? impl_->exitSignal() : nullptr;
}
// All public routes commit only a successfully initialized candidate. Keep
// the existing scene and its render outcome on allocation/launch failure;
// only the composition entry point may publish a route-specific retry.
template<class Launch>
bool NativePluginSession::startCandidate(std::string &error, bool compositionRoute, Launch launch) {
  initializationTimedOutInPlugin_ = false;
  stagingBusy_ = false;
  outputRetry_ = OutputRetry::None;
  std::unique_ptr<Impl> candidate;
  try {
    candidate = std::make_unique<Impl>();
    launch(*candidate);
    impl_ = std::move(candidate);
    stoppedRemoval_ = {};
    renderTimedOut_ = false;
    return true;
  } catch (const std::exception &failure) {
    if (candidate) {
      initializationTimedOutInPlugin_ = candidate->initializationTimedOutInPlugin;
      stagingBusy_ = candidate->retry.exhausted;
      if (compositionRoute)
        outputRetry_ = candidate->outputRetry;
    }
    error = failure.what();
    return false;
  }
}
bool NativePluginSession::start(ID3D11Device *device, const fs::path &root, const fs::path &module,
                                unsigned width, unsigned height, const std::string &json,
                                std::string &error, HANDLE cancel, const ExecutableLaunchPolicy &policy) {
  return startCandidate(error, false, [&](Impl &candidate) {
    candidate.launch(device, nullptr, root, module, width, height, json, {}, nullptr, false, 5000, cancel, 0, policy);
  });
}
bool NativePluginSession::startData(ID3D11Device *device, const fs::path &root,
                                    unsigned width, unsigned height, const std::string &description,
                                    std::string &error, HANDLE cancel) {
  return startCandidate(error, false, [&](Impl &candidate) {
    candidate.launch(device, nullptr, root, {}, width, height, description, {}, nullptr, false, 5000, cancel, 0, {}, true);
  });
}
bool NativePluginSession::start12(ID3D12Device *device, const fs::path &root, const fs::path &module,
                                  unsigned width, unsigned height, const std::string &json, std::string &error,
                                  DWORD initializeTimeout, HANDLE cancel, DWORD initGraceMs, const ExecutableLaunchPolicy &policy) {
  return startCandidate(error, false, [&](Impl &candidate) {
    candidate.launch(nullptr, device, root, module, width, height, json, {}, nullptr, false, initializeTimeout, cancel, initGraceMs, policy);
  });
}
bool NativePluginSession::startComposition(LUID adapter, HANDLE surface, const fs::path &root,
                                            const fs::path &module, unsigned width, unsigned height,
                                            const std::string &json, std::string &error, bool premultipliedAlpha,
                                            DWORD initializeTimeout, HANDLE cancel, DWORD initGraceMs,
                                            const ExecutableLaunchPolicy &policy, ID3D12Device **cancelledDevice,
                                            ID3D12CommandQueue *previousQueue) {
  if (cancelledDevice)
    *cancelledDevice = nullptr;
  return startCandidate(error, true, [&](Impl &candidate) {
    candidate.launch(nullptr, nullptr, root, module, width, height, json, adapter, surface,
                     premultipliedAlpha, initializeTimeout, cancel, initGraceMs, policy, false, cancelledDevice, previousQueue);
  });
}
void NativePluginSession::requestPreview(bool enabled, bool due) {
  if (impl_ && (impl_->composition || impl_->surface12) && !mailboxPending())
    impl_->msg->previewRequested = enabled ? (due ? 2u : 1u) : 0u;
}
const PreviewPixels *NativePluginSession::previewFrame(bool &delayed) const {
  if (!impl_ || (!impl_->composition && !impl_->surface12) || mailboxPending()) return nullptr;
  const auto ready = impl_->msg->previewReady;
  delayed = ready == 2;
  return ready == 1 || delayed ? &impl_->msg->previewPixels : nullptr;
}
bool NativePluginSession::renderPending() const noexcept {
  return impl_ && (impl_->pendingOperation == Operation::Render ||
                   impl_->shared11ReadyAt || impl_->shared12ReadyAt);
}
bool NativePluginSession::eventPending() const noexcept {
  return impl_ && impl_->pendingOperation == Operation::Event;
}
bool NativePluginSession::hitTestPending() const noexcept {
  return impl_ && impl_->pendingOperation == Operation::HitTest;
}
bool NativePluginSession::mailboxPending() const noexcept {
  return impl_ && (impl_->pendingOperation || impl_->shared11ReadyAt || impl_->shared12ReadyAt);
}
HANDLE NativePluginSession::pendingWakeHandle() noexcept {
  if (!impl_) return nullptr;
  auto &state = *impl_;
  if (state.pendingOperation)
    return state.mailboxIdle ? nullptr : state.response.value;
  if (!state.shared12ReadyAt || state.shared12WorkerReady || state.workerFenceWakeFailed)
    return nullptr;
  // A window message can interrupt the wait arbitrarily often. Arm once
  // per worker submission. A late wake for an earlier value is harmless:
  // render12 always re-reads the numerical fence before handing off.
  const auto workerDone = state.handoff + 1;
  if (state.workerFenceWakeValue != workerDone) {
    if (!state.workerFenceWake.value)
      state.workerFenceWake.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!state.workerFenceWake.value ||
        FAILED(state.fence12->SetEventOnCompletion(workerDone, state.workerFenceWake.value))) {
      state.workerFenceWakeFailed = true;
      return nullptr;
    }
    state.workerFenceWakeValue = workerDone;
  }
  return state.workerFenceWake.value;
}
void NativePluginSession::consumePendingWake(HANDLE signaled) noexcept {
  // A response returns ownership even if this scene is retired before the
  // next poll. A fence wake alone never grants access to the texture.
  if (impl_ && impl_->pendingOperation && signaled == impl_->response.value)
    impl_->mailboxIdle = true;
}
std::shared_ptr<Dx12Output> NativePluginSession::compositionOutput() const noexcept {
  return impl_ ? impl_->composition : nullptr;
}
bool NativePluginSession::renderComposition(double seconds, int32_t &delay, CompositionFrame frame,
                                             HRESULT &present, std::string &error, HANDLE cancel) {
  auto output = compositionOutput();
  if (!output) {
    error = "No active D3D12 composition output";
    return false;
  }
  const bool discard = frame == CompositionFrame::Discard || frame == CompositionFrame::Validate;
  const bool interactive = frame == CompositionFrame::Interactive || frame == CompositionFrame::Discard;
  if (frame == CompositionFrame::Discard && !renderPending()) {
    error = "No pending frame to discard";
    return false;
  }
  impl_->validating = frame == CompositionFrame::Validate;
  const auto copy = [&](ID3D12Resource *surface, ID3D12Fence *fence, UINT64 done, std::string &failure) {
    if (interactive)
      return output->pollFrame(surface, fence, done, failure, discard);
    return output->copyFrame(surface, fence, done, failure, discard)
        ? FrameHandoff::Completed : FrameHandoff::Failed;
  };
  if (!render12(seconds, delay, copy, error, cancel, interactive))
    return false;
  if (renderPending()) {
    delay = 0;
    present = DXGI_ERROR_WAS_STILL_DRAWING;
    return true;
  }
  present = S_OK;
  if (delay >= -1)
    return true;
  error = "Invalid composition frame delay " + std::to_string(delay) + " " + impl_->diagnosticSummary();
  stop();
  return false;
}
DeviceRemoval NativePluginSession::deviceRemoval() const noexcept {
  if (!impl_)
    return stoppedRemoval_;
  if (const auto &chain = impl_->composition; chain && chain->device()) {
    const auto child = DeviceRemoval::host(DeviceRemoval::Source::Composition, chain->adapterLuid,
                                            chain->device()->GetDeviceRemovedReason());
    if (child)
      return child;
  }
  return impl_->surface12 ? DeviceRemoval::worker(impl_->workerAdapter,
      InterlockedCompareExchange(&impl_->msg->compositionDeviceRemoved, 0, 0)) : DeviceRemoval{};
}
bool NativePluginSession::failWorker(std::string &error, const char *message) {
  error = message;
  stop();
  return false;
}
bool NativePluginSession::render12(double seconds,int32_t &nextDelay,const Copy12 &copy,std::string &error,
                                   HANDLE cancel, bool interactive) {
  if(!impl_ || !impl_->surface12) { error="No active D3D12 wallpaper"; return false; }
  if (mailboxPending() && !(interactive && renderPending())) {
    error = "Wallpaper mailbox is pending";
    return false;
  }
  try {
    checkCancellation(cancel);
    const auto workerDone=impl_->handoff+1;
    if (!impl_->shared12ReadyAt) {
      if (!renderPending()) {
        impl_->msg->waitValue=impl_->handoff;
        impl_->msg->signalValue = workerDone;
        impl_->msg->seconds = seconds;
      }
      impl_->call(Operation::Render, 500, cancel, 0, interactive);
      if (renderPending())
        return true;
      if (interactive)
        impl_->shared12ReadyAt = GetTickCount64();
    }
    // Preserve the old separate one-second budgets: worker GPU completion
    // followed by host allocator availability. Neither waits on the player
    // thread. The second budget starts once, not on each pending poll.
    constexpr DWORD fenceTimeoutMs = 1000;
    if (interactive && !impl_->shared12WorkerReady) {
      const auto reached = impl_->fence12->GetCompletedValue();
      if (reached == UINT64_MAX)
        throw std::runtime_error("D3D12 device removed");
      if (reached < workerDone) {
        if (GetTickCount64() - *impl_->shared12ReadyAt < fenceTimeoutMs)
          return true;
        throw std::runtime_error("D3D12 frame did not complete: worker fence");
      }
      impl_->shared12WorkerReady = true;
      impl_->shared12ReadyAt = GetTickCount64();
    }
    const auto result = copy(impl_->surface12.Get(), impl_->fence12.Get(), workerDone, error);
    if (result == FrameHandoff::Pending) {
      if (interactive && GetTickCount64() - *impl_->shared12ReadyAt < fenceTimeoutMs)
        return true;
      throw std::runtime_error("D3D12 frame did not complete: host fence");
    }
    if (result != FrameHandoff::Completed) {
      stop();
      return false;
    }
    impl_->shared12ReadyAt.reset();
    impl_->shared12WorkerReady = false;
    impl_->handoff = workerDone + 1;
    nextDelay = impl_->msg->delay;
    return true;
  } catch (const std::exception &e) {
    return failWorker(error, e.what());
  }
}
bool NativePluginSession::pollExitedRender(std::string &error) {
  if (!renderPending() || active()) {
    error = "No exited wallpaper Render to poll";
    return false;
  }
  // Every worker is offscreen. Never submit the final frame of an exited scene.
  if (impl_->shared11ReadyAt || impl_->shared12ReadyAt) {
    // The exited worker already replied. There is no future consumer.
    impl_->shared11ReadyAt.reset();
    impl_->shared12ReadyAt.reset();
    impl_->shared12WorkerReady = false;
    return true;
  }
  try {
    impl_->call(Operation::Render, 500, nullptr, 0, true);
    return true;
  } catch (const std::exception &e) {
    return failWorker(error, e.what());
  }
}
bool NativePluginSession::event(const A75Event &event, std::string &error, bool interactive) {
  if (mailboxPending()) {
    error = "Wallpaper mailbox is pending";
    return false;
  }
  if (!impl_) {
    error = "Wallpaper worker is inactive";
    return false;
  }
  try {
    auto msg = impl_->msg;
    msg->type = event.type;
    msg->width = event.width;
    msg->height = event.height;
    msg->seconds = event.seconds;
    msg->x = event.x;
    msg->y = event.y;
    textField(msg->code, sizeof(msg->code), event.code);
    textField(msg->settings, sizeof(msg->settings), event.settings_json);
    impl_->lastEventType = event.type;
    impl_->advanceEvent(interactive);
    return true;
  } catch (const std::exception &e) {
    return failWorker(error, e.what());
  }
}
bool NativePluginSession::pollEvent(uint32_t &type, std::string &error) {
  if (!eventPending()) {
    error = "No pending wallpaper input";
    return false;
  }
  try {
    type = impl_->lastEventType;
    impl_->advanceEvent(true);
    return true;
  } catch (const std::exception &e) {
    return failWorker(error, e.what());
  }
}
std::string NativePluginSession::takeSettingsPatch() {
  return impl_ ? std::exchange(impl_->patch, {}) : std::string{};
}
bool NativePluginSession::hitTest(float x, float y, bool &hit, std::string &error, bool interactive) {
  if (!impl_) {
    error = "Wallpaper worker is inactive";
    hit = false;
    return false;
  }
  try {
    if (mailboxPending() || !impl_->hasHitTest) {
      hit = false;
      return true;
    }
    impl_->msg->x = x;
    impl_->msg->y = y;
    impl_->call(Operation::HitTest, 250, nullptr, 0, interactive);
    hit = !hitTestPending() && impl_->msg->hit != 0;
    return true;
  } catch (const std::exception &e) {
    hit = false;
    return failWorker(error, e.what());
  }
}
bool NativePluginSession::pollHitTest(std::string &error) {
  if (!hitTestPending()) {
    error = "No pending wallpaper hit test";
    return false;
  }
  try {
    // WM_NCHITTEST already returned HTTRANSPARENT. The result is no longer
    // relevant to that point, and must never authorize a later capture.
    impl_->call(Operation::HitTest, 250, nullptr, 0, true);
    return true;
  } catch (const std::exception &e) {
    return failWorker(error, e.what());
  }
}
namespace detail {
// Called after a DX11 worker reply. A mailbox reply alone does not grant
// texture access: return ownership only after the real keyed mutex does.
FrameHandoff completeShared11Handoff(IDXGIKeyedMutex *mutex, ID3D11DeviceContext *context,
                                     ID3D11Texture2D *surface, ID3D11Texture2D *target,
                                     const std::optional<ULONGLONG> &readyAt, bool discard) {
  constexpr DWORD handoffTimeout = 150;
  const HRESULT acquired = mutex->AcquireSync(1, readyAt ? 0 : handoffTimeout);
  if (readyAt && acquired == WAIT_TIMEOUT && GetTickCount64() - *readyAt < handoffTimeout)
    return FrameHandoff::Pending;
  if (acquired != S_OK)
    throw std::runtime_error("Wallpaper shared texture timed out");
  if (!discard) {
    context->CopyResource(target, surface);
    context->Flush();
  }
  checkHr(mutex->ReleaseSync(0), "Release shared texture");
  return FrameHandoff::Completed;
}
} // namespace detail
bool NativePluginSession::render(ID3D11Texture2D *target, double seconds, int32_t &nextDelay, std::string &error,
                                 SharedFrame11 mode) {
  const bool interactive = mode != SharedFrame11::Synchronous;
  const bool discard = mode == SharedFrame11::Discard;
  if (mailboxPending() && !(interactive && renderPending())) {
    error = "Wallpaper mailbox is pending";
    return false;
  }
  if (!impl_ || !impl_->surface || !impl_->mutex) {
    error = "Wallpaper worker is inactive";
    return false;
  }
  try {
    if (discard && !renderPending())
      throw std::runtime_error("No pending D3D11 Render to discard");
    if (!discard) {
      if (!target)
        throw std::runtime_error("No active host render target");
      D3D11_TEXTURE2D_DESC host{};
      target->GetDesc(&host);
      if (host.Width != impl_->width || host.Height != impl_->height ||
          host.Format != DXGI_FORMAT_R8G8B8A8_UNORM || host.SampleDesc.Count != 1 ||
          host.ArraySize != 1 || host.MipLevels != 1)
        throw std::runtime_error("Host output size or format changed");
    }
    if (!impl_->shared11ReadyAt) {
      if (!renderPending())
        impl_->msg->seconds = seconds;
      impl_->call(Operation::Render, 500, nullptr, 0, interactive);
      if (renderPending())
        return true;
      if (interactive)
        impl_->shared11ReadyAt = GetTickCount64();
    }
    if (detail::completeShared11Handoff(impl_->mutex.Get(), impl_->context.Get(), impl_->surface.Get(),
                                        target, impl_->shared11ReadyAt, discard) == FrameHandoff::Pending)
      return true;
    impl_->shared11ReadyAt.reset();
    nextDelay = impl_->msg->delay;
    return true;
  } catch (const std::exception &e) {
    return failWorker(error, e.what());
  }
}
} // namespace action75
