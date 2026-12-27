#pragma once
#include <windows.h>

namespace action75::detail {
inline bool processIsAppContainer(HANDLE process) noexcept {
  HANDLE token = nullptr;
  if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return false;
  DWORD value = 0, needed = 0;
  const bool result = GetTokenInformation(token, TokenIsAppContainer, &value, sizeof(value), &needed) &&
                      value != 0;
  CloseHandle(token);
  return result;
}

inline bool processHasOrdinaryRenderToken(HANDLE process) noexcept {
  HANDLE token = nullptr;
  if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return false;
  DWORD container = 1, needed = 0;
  TOKEN_ELEVATION elevation{1};
  TOKEN_ELEVATION_TYPE type = TokenElevationTypeFull;
  alignas(TOKEN_MANDATORY_LABEL) BYTE label[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE]{};
  bool normal = GetTokenInformation(token, TokenIsAppContainer, &container, sizeof(container), &needed) &&
      !container &&
      GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &needed) &&
      !elevation.TokenIsElevated &&
      GetTokenInformation(token, TokenElevationType, &type, sizeof(type), &needed) &&
      type != TokenElevationTypeFull &&
      GetTokenInformation(token, TokenIntegrityLevel, label, sizeof(label), &needed);
  if (normal) {
    const auto sid = reinterpret_cast<TOKEN_MANDATORY_LABEL *>(label)->Label.Sid;
    normal = IsValidSid(sid) && *GetSidSubAuthorityCount(sid) == 1 &&
        *GetSidSubAuthority(sid, 0) == SECURITY_MANDATORY_MEDIUM_RID;
  }
  // Also reject a custom medium token with an enabled Administrators SID.
  // A UAC filtered token has the SID deny-only and remains ordinary.
  if (normal) {
    alignas(TOKEN_GROUPS) BYTE groups[16384]{};
    alignas(DWORD) BYTE admin[SECURITY_MAX_SID_SIZE]{};
    DWORD adminBytes = sizeof(admin);
    normal = GetTokenInformation(token, TokenGroups, groups, sizeof(groups), &needed) &&
             CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admin, &adminBytes);
    if (normal) {
      const auto list = reinterpret_cast<TOKEN_GROUPS *>(groups);
      for (DWORD i = 0; i < list->GroupCount; ++i) {
        const auto &group = list->Groups[i];
        if ((group.Attributes & SE_GROUP_ENABLED) &&
            !(group.Attributes & SE_GROUP_USE_FOR_DENY_ONLY) && EqualSid(group.Sid, admin)) {
          normal = false;
          break;
        }
      }
    }
  }
  CloseHandle(token);
  return normal;
}
inline bool processInRenderJob(HANDLE process, HANDLE job = nullptr) noexcept {
  BOOL inJob = FALSE;
  return IsProcessInJob(process, job, &inJob) && inJob;
}
} // namespace action75::detail
