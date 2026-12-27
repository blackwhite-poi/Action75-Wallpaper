#include "MonitorSelection.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <numeric>
#include <setupapi.h>

namespace action75 {
namespace {
template <class Item, class Predicate>
const Item *uniqueMatch(const std::vector<Item> &list, Predicate matches) {
  const Item *result = nullptr;
  for (const auto &item : list) {
    if (!matches(item))
      continue;
    if (result)
      return nullptr;
    result = &item;
  }
  return result;
}

std::wstring serialFromEdid(const std::vector<BYTE> &edid) {
  constexpr std::array<BYTE, 8> header{0, 255, 255, 255, 255, 255, 255, 0};
  if (edid.size() < 128 || !std::equal(header.begin(), header.end(), edid.begin()) ||
      (std::accumulate(edid.begin(), edid.begin() + 128, 0u) & 255u) != 0)
    return {};

  const auto model = (std::uint32_t(edid[8]) << 24) | (std::uint32_t(edid[9]) << 16) |
                     (std::uint32_t(edid[11]) << 8) | edid[10];
  const auto prefix = std::to_wstring(model) + L":";
  for (std::size_t offset = 54; offset + 18 <= 126; offset += 18) {
    const auto *descriptor = edid.data() + offset;
    if (descriptor[0] || descriptor[1] || descriptor[2] || descriptor[3] != 0xff ||
        descriptor[4])
      continue;
    std::wstring text;
    for (std::size_t i = 5; i < 18 && descriptor[i] >= 32 && descriptor[i] < 127; ++i)
      text += static_cast<wchar_t>(descriptor[i]);
    const auto first = text.find_first_not_of(L' ');
    if (first == std::wstring::npos)
      continue;
    text = text.substr(first, text.find_last_not_of(L' ') - first + 1);
    if (text.find_first_not_of(L'0') != std::wstring::npos)
      return prefix + L"text:" + text;
  }
  const auto number = std::uint32_t(edid[12]) | (std::uint32_t(edid[13]) << 8) |
                      (std::uint32_t(edid[14]) << 16) | (std::uint32_t(edid[15]) << 24);
  return number != 0 && number != 0xffffffffu ? prefix + std::to_wstring(number) : std::wstring{};
}

std::wstring monitorSerial(HDEVINFO devices, const std::wstring &path) {
  if (devices == INVALID_HANDLE_VALUE)
    return {};
  SP_DEVICE_INTERFACE_DATA interfaceData{};
  interfaceData.cbSize = sizeof(interfaceData);
  if (!SetupDiOpenDeviceInterfaceW(devices, path.c_str(), 0, &interfaceData))
    return {};
  SP_DEVINFO_DATA deviceData{};
  deviceData.cbSize = sizeof(deviceData);
  DWORD required = 0;
  // The size query also returns the device node for the interface.
  if (!SetupDiGetDeviceInterfaceDetailW(devices, &interfaceData, nullptr, 0, &required,
                                        &deviceData) && GetLastError() != ERROR_INSUFFICIENT_BUFFER)
    return {};
  const auto key = SetupDiOpenDevRegKey(devices, &deviceData, DICS_FLAG_GLOBAL, 0, DIREG_DEV,
                                       KEY_QUERY_VALUE);
  if (key == INVALID_HANDLE_VALUE)
    return {};
  DWORD size = 0;
  std::vector<BYTE> edid;
  if (RegGetValueW(key, nullptr, L"EDID", RRF_RT_REG_BINARY, nullptr, nullptr, &size) ==
          ERROR_SUCCESS && size >= 128 && size <= 32768) {
    edid.resize(size);
    if (RegGetValueW(key, nullptr, L"EDID", RRF_RT_REG_BINARY, nullptr, edid.data(), &size) ==
        ERROR_SUCCESS)
      edid.resize(size);
    else
      edid.clear();
  }
  RegCloseKey(key);
  return serialFromEdid(edid);
}

struct DisplayPath {
  std::wstring source;
  std::wstring target;
};

std::vector<DisplayPath> activePaths() {
  constexpr UINT flags = QDC_ONLY_ACTIVE_PATHS;
  for (unsigned attempt = 0; attempt < 3; ++attempt) {
    UINT32 pathCount = 0, modeCount = 0;
    if (GetDisplayConfigBufferSizes(flags, &pathCount, &modeCount) != ERROR_SUCCESS || !pathCount)
      return {};
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    const auto result = QueryDisplayConfig(flags, &pathCount, paths.data(), &modeCount, modes.data(),
                                           nullptr);
    if (result == ERROR_INSUFFICIENT_BUFFER)
      continue;
    if (result != ERROR_SUCCESS)
      return {};
    std::vector<DisplayPath> out;
    for (UINT32 i = 0; i < pathCount; ++i) {
      const auto &path = paths[i];
      DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
      source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source),
                       path.sourceInfo.adapterId, path.sourceInfo.id};
      if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS)
        return {};
      DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
      target.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof(target),
                       path.targetInfo.adapterId, path.targetInfo.id};
      const bool identified = path.targetInfo.targetAvailable &&
                              DisplayConfigGetDeviceInfo(&target.header) == ERROR_SUCCESS;
      // Keep unresolved paths in the list so cloned sources still count as ambiguous.
      out.push_back({source.viewGdiDeviceName, identified ? target.monitorDevicePath : L""});
    }
    return out;
  }
  return {};
}
}

DisplayClaims::~DisplayClaims() {
  if (legacyProcess_)
    CloseHandle(legacyProcess_);
  for (const auto &claim : held_)
    CloseHandle(claim.second);
}

bool DisplayClaims::legacyConflict(const RECT &bounds) {
  if (legacyProcess_) {
    if (WaitForSingleObject(legacyProcess_, 0) != WAIT_OBJECT_0)
      return true;
    CloseHandle(legacyProcess_);
    legacyProcess_ = nullptr;
  }
  // Pre-protocol players also keep their hidden control HWND over the target
  // when rendering into Explorer. Only inspect that class, without sending IPC.
  HWND peer = nullptr;
  while ((peer = FindWindowExW(nullptr, peer, L"Action75NativeWindow", nullptr))) {
    DWORD pid = 0;
    GetWindowThreadProcessId(peer, &pid);
    if (pid == GetCurrentProcessId() || GetPropW(peer, ProtocolProperty))
      continue;
    RECT other{}, overlap{};
    if (!GetWindowRect(peer, &other))
      return true;
    if (!IntersectRect(&overlap, &other, &bounds))
      continue;
    legacyProcess_ = OpenProcess(SYNCHRONIZE, FALSE, pid);
    return true;
  }
  return false;
}

bool DisplayClaims::acquire(const DisplayIdentity &identity) {
  if (identity.path.empty())
    return false;
  // Local names are session-scoped and independent of installation roots.
  // A bounded name also accommodates interface paths exceeding MAX_PATH.
  // A hash collision can only exclude another player, never grant ownership.
  const auto claim = [&](const std::wstring &value, std::uint64_t kind) {
    auto key = 14695981039346656037ull ^ kind;
    for (const auto c : value)
      key = (key ^ c) * 1099511628211ull;
    for (const auto &entry : held_)
      if (entry.first == key)
        return true;
    const auto name = L"Local\\Action75.Output.v1." + std::to_wstring(key);
    // Object existence is the claim. Do not wait for or inherit an abandoned mutex.
    const auto handle = CreateMutexW(nullptr, FALSE, name.c_str());
    if (!handle)
      return false;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
      CloseHandle(handle);
      return false;
    }
    held_.emplace_back(key, handle);
    return true;
  };
  std::wstring path = identity.path;
  if (!LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, identity.path.data(),
                     static_cast<int>(path.size()), path.data(), static_cast<int>(path.size()),
                     nullptr, nullptr, 0))
    return false;
  const auto before = held_.size();
  held_.reserve(before + 2);
  if (!claim(path, 0))
    return false;
  if (identity.serial.empty() || claim(identity.serial, 1))
    return true;
  if (held_.size() > before) {
    CloseHandle(held_.back().second);
    held_.pop_back();
  }
  return false;
}

std::vector<Monitor> monitors() {
  std::vector<Monitor> result;
  if (!EnumDisplayMonitors(nullptr, nullptr,
                          [](HMONITOR h, HDC, LPRECT, LPARAM data) -> BOOL {
                            MONITORINFOEXW info{};
                            info.cbSize = sizeof(info);
                            if (!GetMonitorInfoW(h, &info))
                              return FALSE;
                            reinterpret_cast<std::vector<Monitor> *>(data)->push_back(
                                {info.szDevice, info.rcMonitor, info.rcWork,
                                 (info.dwFlags & MONITORINFOF_PRIMARY) != 0, {}});
                            return TRUE;
                          }, reinterpret_cast<LPARAM>(&result)))
    return {};
  const auto paths = activePaths();
  const auto devices = SetupDiCreateDeviceInfoList(nullptr, nullptr);
  for (auto &monitor : result) {
    const auto *path = uniqueMatch(paths, [&](const auto &p) { return p.source == monitor.device; });
    if (path && !path->target.empty())
      monitor.identity = {path->target, monitorSerial(devices, path->target)};
  }
  if (devices != INVALID_HANDLE_VALUE)
    SetupDiDestroyDeviceInfoList(devices);
  return result;
}

bool matchesOutput(const std::vector<Monitor> &list, const DisplayIdentity &identity,
                   const std::wstring &device, const RECT &window) {
  const auto *target = resolveMonitor(list, identity);
  return target && target->device == device && target->identity.path == identity.path &&
         target->identity.serial == identity.serial && EqualRect(&window, &target->bounds);
}

const Monitor *resolveMonitor(const std::vector<Monitor> &list, const DisplayIdentity &wanted) {
  if (wanted.path.empty() || wanted.path.find(L'\0') != std::wstring::npos ||
      wanted.serial.find(L'\0') != std::wstring::npos)
    return nullptr;
  // A known serial must remain available and unique, including across a port change.
  const auto *match = uniqueMatch(list, [&](const Monitor &m) {
    return wanted.serial.empty() ? CompareStringOrdinal(m.identity.path.c_str(), -1,
        wanted.path.c_str(), -1, TRUE) == CSTR_EQUAL : m.identity.serial == wanted.serial;
  });
  if (!match || match->primary || match->identity.path.empty() || match->device.empty() ||
      IsRectEmpty(&match->bounds))
    return nullptr;
  return uniqueMatch(list, [&](const Monitor &m) {
    return m.device == match->device ||
           (!match->identity.serial.empty() && m.identity.serial == match->identity.serial) ||
           CompareStringOrdinal(m.identity.path.c_str(), -1, match->identity.path.c_str(), -1,
                                TRUE) == CSTR_EQUAL;
  });
}
}
