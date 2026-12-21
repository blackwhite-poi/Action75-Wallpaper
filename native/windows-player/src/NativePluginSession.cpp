#include "NativePath.h"
#include "NativePluginSession.h"
#include "NativePluginWire.h"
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
  Attributes() {
    SIZE_T size = 0;
    constexpr DWORD count = 3; // AppContainer, handle allowlist, kill-on-close job.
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
void checkCancellation(HANDLE cancel) {
  if (!cancel)
    return;
  const auto state = WaitForSingleObject(cancel, 0);
  if (state == WAIT_OBJECT_0)
    throw std::runtime_error("Wallpaper selection cancelled");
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

std::wstring_view stageIdentity(std::wstring_view fileName) noexcept {
  constexpr size_t GuidSize = 36;
  if (fileName.size() != StagePrefix.size() + GuidSize ||
      fileName.substr(0, StagePrefix.size()) != StagePrefix)
    return {};
  const auto identity = fileName.substr(StagePrefix.size(), GuidSize);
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
      !owner || !acl || acl->AceCount != 3 ||
      !GetSecurityDescriptorControl(descriptor.value, &control, &revision) ||
      !(control & SE_DACL_PROTECTED) ||
      !GetTokenInformation(GetCurrentProcessToken(), TokenUser, user, sizeof(user), &needed) ||
      !EqualSid(owner, reinterpret_cast<TOKEN_USER *>(user)->User.Sid))
    return false;
  PSID sid = nullptr;
  if (FAILED(DeriveAppContainerSidFromAppContainerName(profile.c_str(), &sid)))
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
    if (ace->Mask == (FILE_GENERIC_READ | FILE_GENERIC_EXECUTE) && EqualSid(&ace->SidStart, sid))
      matches |= 4;
  }
  FreeSid(sid);
  return matches == 7;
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
      const bool exe = !i && path.filename() == L"Action75WallpaperWorker.exe";
      // An open executable image denies write access even for a suspended
      // Worker. Keep the exclusive handle through disposition to block launches.
      const DWORD access = FILE_READ_ATTRIBUTES | DELETE | (exe ? GENERIC_WRITE : 0);
      tree.emplace_back(CreateFileW(path.c_str(), access, exe ? 0 : FILE_SHARE_READ,
                                    nullptr, OPEN_EXISTING, NoFollow, nullptr));
      if (tree.back().value == INVALID_HANDLE_VALUE ||
          !GetFileInformationByHandle(tree.back().value, &info) ||
          (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_READONLY)))
        return false;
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
    const auto identity = stageIdentity(name);
    if (identity.empty())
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
    const auto profile = L"Action75.Wallpaper." + std::wstring(identity);
    if (!reclaimStage(stage, profile, recorded, attempts)) {
      if (recorded)
        requestCleanupScan();
      continue;
    }
    const auto result = removeProfile(profile.c_str());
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
    DWORD removal = removeStage(stage);
    constexpr DWORD delays[]{20, 50, 100};
    for (const auto delay : delays) {
      if (removal != ERROR_SHARING_VIOLATION && removal != ERROR_LOCK_VIOLATION &&
          removal != ERROR_ACCESS_DENIED && removal != ERROR_DIR_NOT_EMPTY)
        break;
      Sleep(delay);
      removal = removeStage(stage);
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

  static void CALLBACK finish(PTP_CALLBACK_INSTANCE callback, void *context,
                              PTP_WAIT wait, TP_WAIT_RESULT result) noexcept {
    std::unique_ptr<DeferredWorkerCleanup> cleanup(static_cast<DeferredWorkerCleanup *>(context));
    SetThreadpoolWait(wait, nullptr, nullptr);
    CloseThreadpoolWait(wait);
    if (result != WAIT_OBJECT_0)
      return;
    CallbackMayRunLong(callback);
    cleanExitedWorker(cleanup->stage, cleanup->profile.empty() ? nullptr : cleanup->profile.c_str());
  }
};

void deferWorkerCleanup(Handle &process, fs::path &stage, std::wstring &profile) noexcept {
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
  cleanup->process.value = std::exchange(process.value, nullptr);
  const auto handle = cleanup.release()->process.value;
  SetThreadpoolWait(wait, handle, nullptr);
}
} // namespace
struct NativePluginSession::Impl {
  StageRetry retry;
  DWORD graceUsed = 0;
  fs::path stage;
  std::wstring profile;
  PSID sid = nullptr;
  HDESK desktop = nullptr;
  Handle process, job, request, response, mapping, shared, sharedFence;
  bool composition = false;
  // The mailbox holds one request. Only a reply gives it back to the host.
  bool mailboxIdle = false;
  bool renderPending = false;
  bool renderTimedOut = false;
  bool interactionSinceFrame = false;
  bool renderGraceUsed = false;
  static constexpr DWORD RenderGraceMs = 6000;
  bool renderGraceActive = false;
  ULONGLONG renderStarted = 0, lastFrame = 0, frameCount = 0;
  unsigned lastEventType = 0;
  bool initializationTimedOutInPlugin = false;
  bool compositionDeviceUnsupported = false;
  ComPtr<ID3D12Resource> surface12;
  ComPtr<ID3D12Fence> fence12;
  UINT64 handoff=0;
  Mailbox *msg = nullptr;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<ID3D11Texture2D> surface;
  ComPtr<IDXGIKeyedMutex> mutex;
  unsigned width = 0, height = 0;
  bool hasHitTest = true;
  std::string patch;
  ~Impl() {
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
    if (exited)
      cleanExitedWorker(stage, sid ? profile.c_str() : nullptr);
    else
      deferWorkerCleanup(process, stage, profile);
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
    // Shared DX12 copyFrame already waits for workerDone before returning.
    // Composition alone can still have the prior submission in flight here.
    if (composition && (operation == Operation::Event || operation == Operation::HitTest ||
                        operation == Operation::Render)) {
      // A callback first waits for the prior submission. Validation also waits for its new frame.
      timeout += FrameCompletionTimeoutMs;
      if (operation == Operation::Render && msg->waitForFrame)
        timeout += FrameCompletionTimeoutMs;
    }
    const auto started = renderPending ? renderStarted : GetTickCount64();
    if (!renderPending) {
      msg->operation = operation;
      msg->diagnostic[0] = 0;
      msg->status = E_PENDING;
      mailboxIdle = false;
      if (interactive)
        renderStarted = started;
      check(SetEvent(request.value), "Signal wallpaper worker");
    }
    HANDLE wait[] = {response.value, process.value, cancel};
    // Avoid holding the window/input thread while a shader or asset is loaded.
    // Subsequent ticks only poll. The deadline always refers to the first send.
    const DWORD slice = interactive ? (renderPending ? 0 : 8) : timeout;
    DWORD result = WaitForMultipleObjects(cancel ? 3 : 2, wait, FALSE, slice);
    if (interactive && result == WAIT_TIMEOUT) {
      const auto elapsed = GetTickCount64() - started;
      if (elapsed >= timeout && interactionSinceFrame && !renderGraceUsed &&
          InterlockedCompareExchange(&msg->lastPhase, 0, 0) == static_cast<LONG>(WorkerPhase::PluginRender) + 1 &&
          !InterlockedCompareExchange(&msg->compositionDeviceRemoved, 0, 0)) {
        // Some plugins build pipelines on first input, long after startup.
        // One allowance per session, never for a GPU wait or an idle hang.
        renderGraceUsed = true;
        renderGraceActive = true;
      }
      if (renderGraceActive)
        timeout += RenderGraceMs;
      if (elapsed < timeout) {
        renderPending = true;
        return;
      }
    }
    renderPending = false;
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
      GetExitCodeProcess(process.value, &code);
      detail << "Wallpaper worker exited (" << code << ')';
    } else if (result == WAIT_OBJECT_0 + 2) {
      detail << "Wallpaper selection cancelled";
    } else if (result == WAIT_OBJECT_0) {
      // Only a completed device-creation failure qualifies for another adapter.
      // Plugin errors, including an identical HRESULT returned later, do not.
      compositionDeviceUnsupported = composition && operation == Operation::Initialize &&
          msg->status == DXGI_ERROR_UNSUPPORTED &&
          InterlockedCompareExchange(&msg->lastPhase, 0, 0) == static_cast<LONG>(WorkerPhase::D3D12Device) + 1;
      detail << std::string(msg->diagnostic, strnlen_s(msg->diagnostic, sizeof(msg->diagnostic)));
    } else {
      detail << "Wallpaper worker wait failed (Win32 " << waitError << ')';
    }
    detail << "; operation=" << operations[static_cast<unsigned>(operation)]
           << " waited_ms=" << GetTickCount64() - started << " deadline_ms=" << timeout
           << ' ' << diagnosticSummary();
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
              HANDLE cancel = nullptr, DWORD initGraceMs = 0) {
    checkCancellation(cancel);
    const fs::path root = fs::absolute(packPath).lexically_normal();
    const fs::path relative =
        (module.is_absolute() ? nativeAbsolutePath(module).lexically_relative(nativeAbsolutePath(root)) : module).lexically_normal();
    if (relative.empty() || relative.has_root_path() || *relative.begin() == L".." ||
        relative.native().find(L':') != std::wstring::npos ||
        _wcsicmp(relative.extension().c_str(), L".dll") != 0)
      throw std::runtime_error("Invalid wallpaper DLL path");
    if ((!device && !device12 && !compositionSurface) || width == 0 || height == 0 ||
        width > 16384 || height > 16384)
      throw std::runtime_error("Invalid wallpaper render target");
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
    auto identity = idString();
    profile = L"Action75.Wallpaper." + identity;
    checkHr(CreateAppContainerProfile(profile.c_str(), L"Action75 Wallpaper",
                                      L"Isolated wallpaper session", nullptr, 0, &sid),
            "Create wallpaper AppContainer");
    LocalMemory sidText, descriptor;
    check(ConvertSidToStringSidW(sid, reinterpret_cast<LPWSTR *>(&sidText.value)),
          "Read worker SID");
    std::wstring acl = L"D:P(A;OICI;FA;;;OW)(A;OICI;FA;;;SY)(A;OICI;GRGX;;;" +
                       std::wstring(static_cast<wchar_t *>(sidText.value)) + L")";
    check(ConvertStringSecurityDescriptorToSecurityDescriptorW(
              acl.c_str(), SDDL_REVISION_1,
              reinterpret_cast<PSECURITY_DESCRIPTOR *>(&descriptor.value), nullptr),
          "Create worker ACL");
    SECURITY_ATTRIBUTES stageAccess{sizeof(stageAccess), descriptor.value, FALSE};
    auto newStage = temp / (std::wstring(StagePrefix) + identity);
    check(CreateDirectoryW(newStage.c_str(), &stageAccess), "Create private worker directory");
    stage = std::move(newStage);
    // Keep the marker open without delete sharing while copying. A killed host
    // leaves a reclaimable partial stage even if the worker was never created.
    Handle lease;
    recordPendingCleanup(stage, nullptr, &lease);
    const auto pack = stage / L"pack";
    copyPack(extendedPath(root), extendedPath(pack), cancel, retry);
    checkCancellation(cancel);
    const auto exe = stage / L"Action75WallpaperWorker.exe";
    copyNewFile(fs::path(hostFile()).parent_path() / exe.filename(), exe, cancel, retry, fs::path("host") / exe.filename());
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    request.reset(CreateEventW(&inherit, FALSE, FALSE, nullptr));
    response.reset(CreateEventW(&inherit, FALSE, FALSE, nullptr));
    mapping.reset(CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE, 0,
                                     sizeof(Mailbox), nullptr));
    check(request.value && response.value && mapping.value, "Allocate worker IPC");
    msg = static_cast<Mailbox *>(
        MapViewOfFile(mapping.value, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Mailbox)));
    check(msg != nullptr, "Map worker IPC");
    composition = compositionSurface != nullptr;
    msg->abi = device12 || composition ? 2 : 1;
    msg->composition = !composition ? CompositionMode::Off :
        premultipliedAlpha ? CompositionMode::Premultiplied : CompositionMode::Opaque;
    if (composition) {
      msg->adapter = compositionAdapter;
      // This surface is created for this session only. The worker receives no
      // host window, desktop, target or composition-device handle.
      check(DuplicateHandle(GetCurrentProcess(), compositionSurface, GetCurrentProcess(),
                            &shared.value, 0, TRUE, DUPLICATE_SAME_ACCESS),
            "Duplicate wallpaper composition surface");
    } else if (device12) {
      msg->adapter = device12->GetAdapterLuid();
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
    std::wstring desktopAcl = L"D:P(A;;GA;;;OW)(A;;GA;;;SY)(A;;0xC7;;;" +
                              std::wstring(static_cast<wchar_t *>(sidText.value)) + L")";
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
    Attributes attributes;
    // Join atomically, so a host killed immediately after CreateProcess cannot
    // strand a suspended process with the image and its private desktop pinned.
    check(UpdateProcThreadAttribute(attributes.list, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
                                    &job.value, sizeof(job.value), nullptr, nullptr),
          "Configure worker job");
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
    cmd << L" \"" << pack.native() << L"\" \"" << extendedPath(pack / relative).native() << L"\"";
    if (sharedFence.value) cmd << L' ' << reinterpret_cast<uintptr_t>(sharedFence.value);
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
          "Launch wallpaper AppContainer");
    process.reset(info.hProcess);
    Handle thread(info.hThread);
    for (auto handle : handles)
      check(SetHandleInformation(handle, HANDLE_FLAG_INHERIT, 0), "Seal inherited handle");
    // Transfer the record to the actual worker before releasing the lease.
    recordPendingCleanup(stage, process.value, &lease);
    lease.reset();
    msg->width = width;
    msg->height = height;
    textField(msg->settings, sizeof(msg->settings), json.c_str());
    workerStart = GetTickCount64();
    check(ResumeThread(thread.value) != static_cast<DWORD>(-1), "Start wallpaper worker");
    call(Operation::Initialize, initializeTimeout, cancel, initGraceMs);
    this->width = width;
    this->height = height;
    hasHitTest = msg->hit >= 0;
  }
};
NativePluginSession::NativePluginSession() = default;
NativePluginSession::~NativePluginSession() = default;
bool NativePluginSession::active() const noexcept {
  return impl_ && WaitForSingleObject(impl_->process.value, 0) == WAIT_TIMEOUT;
}
unsigned NativePluginSession::renderAbi() const noexcept {
  return active() ? (impl_->composition || impl_->surface12 ? 2u : 1u) : 0u;
}
void NativePluginSession::stop() noexcept {
  // Recovery still needs the Worker's device-loss report after the mailbox is unmapped.
  if (impl_) {
    stoppedWithCompositionDeviceLoss_ = compositionDeviceLost();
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
HANDLE NativePluginSession::exitHandle() const noexcept {
    return impl_ ? impl_->process.value : nullptr;
}
bool NativePluginSession::start(ID3D11Device *device, const fs::path &root, const fs::path &module,
                                unsigned width, unsigned height, const std::string &json,
                                std::string &error, HANDLE cancel) {
  try {
    auto candidate = std::make_unique<Impl>();
    candidate->launch(device, nullptr, root, module, width, height, json, {}, nullptr, false, 5000, cancel);
    impl_ = std::move(candidate);
    renderTimedOut_ = false;
    return true;
  } catch (const std::exception &e) {
    error = e.what();
    return false;
  }
}
bool NativePluginSession::start12(ID3D12Device *device,const fs::path &root,const fs::path &module,
                                  unsigned width,unsigned height,const std::string &json,std::string &error,
                                  DWORD initializeTimeout, HANDLE cancel, DWORD initGraceMs) {
  try {
    auto candidate=std::make_unique<Impl>();
    candidate->launch(nullptr,device,root,module,width,height,json,{},nullptr,false,initializeTimeout,cancel,initGraceMs);
    impl_=std::move(candidate);
    renderTimedOut_ = false;
    return true;
  } catch(const std::exception &e) { error=e.what(); return false; }
}
bool NativePluginSession::startComposition(LUID adapter, HANDLE surface, const fs::path &root,
                                            const fs::path &module, unsigned width, unsigned height,
                                            const std::string &json, std::string &error, bool premultipliedAlpha,
                                            DWORD initializeTimeout, HANDLE cancel, DWORD initGraceMs) {
  initializationTimedOutInPlugin_ = false;
  stagingBusy_ = false;
  compositionDeviceUnsupported_ = false;
  auto candidate = std::make_unique<Impl>();
  try {
    candidate->launch(nullptr, nullptr, root, module, width, height, json, adapter, surface,
                      premultipliedAlpha, initializeTimeout, cancel, initGraceMs);
    impl_ = std::move(candidate);
    renderTimedOut_ = false;
    return true;
  } catch (const std::exception &failure) {
    initializationTimedOutInPlugin_ = candidate->initializationTimedOutInPlugin;
    stagingBusy_ = candidate->retry.exhausted;
    compositionDeviceUnsupported_ = candidate->compositionDeviceUnsupported;
    error = failure.what();
    return false;
  }
}
void NativePluginSession::requestPreview(bool enabled, bool due) {
  if (impl_ && impl_->composition && !renderPending())
    impl_->msg->previewRequested = enabled ? (due ? 2u : 1u) : 0u;
}
const PreviewPixels *NativePluginSession::previewFrame() const {
  return impl_ && impl_->composition && !renderPending() && impl_->msg->previewReady
      ? &impl_->msg->previewPixels : nullptr;
}
bool NativePluginSession::renderPending() const noexcept {
  return impl_ && impl_->renderPending;
}
bool NativePluginSession::renderComposition(double seconds, int32_t &delay, CompositionFrame frame,
                                             HRESULT &present, std::string &error, HANDLE cancel) {
  if (!impl_ || !impl_->composition) {
    error = "No active D3D12 composition worker";
    return false;
  }
  try {
    const bool interactive = frame == CompositionFrame::Interactive;
    if (!renderPending()) {
      impl_->msg->seconds = seconds;
      impl_->msg->waitForFrame = frame == CompositionFrame::Validate || frame == CompositionFrame::Prepare;
      impl_->msg->presentPreparedFrame = frame == CompositionFrame::Prepare;
    } else if (!interactive) {
      throw std::runtime_error("Cannot validate a pending composition frame");
    }
    impl_->call(Operation::Render, 500, cancel, 0, interactive);
    if (renderPending()) {
      delay = 0;
      present = DXGI_ERROR_WAS_STILL_DRAWING;
      return true;
    }
    delay = impl_->msg->delay;
    present = impl_->msg->presentResult;
    if (delay < -1 || (FAILED(present) &&
        (frame == CompositionFrame::Prepare || present != DXGI_ERROR_WAS_STILL_DRAWING)))
      throw std::runtime_error("Invalid D3D12 composition result. " + impl_->diagnosticSummary());
    return true;
  } catch (const std::exception &failure) {
    error = failure.what();
    // A late, untagged Render reply must not satisfy a later Event/HitTest.
    // stop() preserves the removal report for the player's recovery decision.
    stop();
    return false;
  }
}
bool NativePluginSession::compositionDeviceLost() const noexcept {
  if (!impl_)
    return stoppedWithCompositionDeviceLoss_;
  return impl_->composition &&
         InterlockedCompareExchange(&impl_->msg->compositionDeviceRemoved, 0, 0) != 0;
}
bool NativePluginSession::render12(double seconds,int32_t &nextDelay,const Copy12 &copy,std::string &error,
                                   HANDLE cancel) {
  if(!impl_ || !impl_->surface12) { error="No active D3D12 wallpaper"; return false; }
  try {
    const auto workerDone=impl_->handoff+1;
    impl_->msg->waitValue=impl_->handoff;
    impl_->msg->signalValue = workerDone;
    impl_->msg->seconds = seconds;
    impl_->call(Operation::Render, 500, cancel);
    if (!copy(impl_->surface12.Get(), impl_->fence12.Get(), workerDone, error)) {
      stop();
      return false;
    }
    impl_->handoff = workerDone + 1;
    nextDelay = impl_->msg->delay;
    return true;
  } catch (const std::exception &e) {
    error = e.what();
    stop();
    return false;
  }
}
bool NativePluginSession::event(const A75Event &event, std::string &error) {
  if (renderPending()) {
    error = "Wallpaper render is pending";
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
    impl_->call(Operation::Event, 250);
    if (event.type == A75_KEY_DOWN || event.type == A75_POINTER_DOWN)
      impl_->interactionSinceFrame = true;
    impl_->patch.assign(msg->patch, strnlen_s(msg->patch, sizeof(msg->patch) - 1));
    return true;
  } catch (const std::exception &e) {
    error = e.what();
    stop();
    return false;
  }
}
std::string NativePluginSession::takeSettingsPatch() {
  return impl_ ? std::exchange(impl_->patch, {}) : std::string{};
}
bool NativePluginSession::hitTest(float x, float y, bool &hit, std::string &error) {
  if (!impl_) {
    error = "Wallpaper worker is inactive";
    hit = false;
    return false;
  }
  try {
    if (renderPending() || !impl_->hasHitTest) {
      hit = false;
      return true;
    }
    impl_->msg->x = x;
    impl_->msg->y = y;
    impl_->call(Operation::HitTest, 250);
    hit = impl_->msg->hit != 0;
    return true;
  } catch (const std::exception &e) {
    error = e.what();
    hit = false;
    stop();
    return false;
  }
}
bool NativePluginSession::render(ID3D11Texture2D *target, double seconds, int32_t &nextDelay, std::string &error) {
  if (!impl_) {
    error = "Wallpaper worker is inactive";
    return false;
  }
  try {
    if (!target)
      throw std::runtime_error("No active host render target");
    D3D11_TEXTURE2D_DESC host{};
    target->GetDesc(&host);
    if (host.Width != impl_->width || host.Height != impl_->height ||
        host.Format != DXGI_FORMAT_R8G8B8A8_UNORM || host.SampleDesc.Count != 1 ||
        host.ArraySize != 1 || host.MipLevels != 1)
      throw std::runtime_error("Host output size or format changed");
    impl_->msg->seconds = seconds;
    impl_->call(Operation::Render, 500);
    if (impl_->mutex->AcquireSync(1, 150) != S_OK)
      throw std::runtime_error("Wallpaper shared texture timed out");
    impl_->context->CopyResource(target, impl_->surface.Get());
    impl_->context->Flush();
    checkHr(impl_->mutex->ReleaseSync(0), "Release shared texture");
    nextDelay = impl_->msg->delay;
    return true;
  } catch (const std::exception &e) {
    error = e.what();
    stop();
    return false;
  }
}
} // namespace action75
