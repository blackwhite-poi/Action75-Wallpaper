#include <windows.h>
#include <userenv.h>
#include <fstream>

// The private desktop fixture supplies an empty file in its own working
// directory. Record one byte per Windows call, including calls from the
// asynchronous selection thread, without collecting paths or identifiers.
extern "C" HRESULT WINAPI TestCreateAppContainerProfile(PCWSTR name, PCWSTR displayName, PCWSTR description,
                                                       PSID_AND_ATTRIBUTES capabilities, DWORD count, PSID *sid) {
  std::fstream attempts("profile-attempts", std::ios::binary | std::ios::in | std::ios::out | std::ios::ate);
  if (!attempts.put('x'))
    return E_FAIL;
  if (GetFileAttributesW(L"allow-profile") == INVALID_FILE_ATTRIBUTES)
    return HRESULT_FROM_WIN32(EPT_S_NOT_REGISTERED);
  // Only a private test fixture can opt into counting real profile creation.
  // The production player is not linked against this test-only implementation.
  const auto create = reinterpret_cast<decltype(&TestCreateAppContainerProfile)>(
      GetProcAddress(GetModuleHandleW(L"userenv.dll"), "CreateAppContainerProfile"));
  return create ? create(name, displayName, description, capabilities, count, sid) : E_UNEXPECTED;
}
