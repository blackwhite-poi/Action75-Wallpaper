#include "NativePluginSession.h"
#include <userenv.h>
#include <iostream>

// Only this test executable links the session against a failing Windows API.
static unsigned profileAttempts = 0;
static bool failProfile = true;
extern "C" HRESULT WINAPI TestCreateAppContainerProfile(PCWSTR name, PCWSTR displayName, PCWSTR description,
                                                       PSID_AND_ATTRIBUTES capabilities, DWORD count, PSID *sid) {
  ++profileAttempts;
  if (failProfile)
    return HRESULT_FROM_WIN32(EPT_S_NOT_REGISTERED);
  // Fall through to the real API for tests of a later launch failure.
  const auto create = reinterpret_cast<decltype(&TestCreateAppContainerProfile)>(
      GetProcAddress(GetModuleHandleW(L"userenv.dll"), "CreateAppContainerProfile"));
  return create ? create(name, displayName, description, capabilities, count, sid) : E_UNEXPECTED;
}

int main() {
  namespace fs = std::filesystem;
  const auto temp = fs::temp_directory_path() / ("a75-fallback-" + std::to_string(GetCurrentProcessId()));
  if (!fs::create_directory(temp) || !SetEnvironmentVariableW(L"TMP", temp.c_str()) ||
      !SetEnvironmentVariableW(L"TEMP", temp.c_str()) || !fs::equivalent(fs::temp_directory_path(), temp))
    return 1;
  action75::NativePluginSession session;
  std::string error;
  // The profile must be created before the surface is shared with the worker.
  const bool started = session.startComposition({}, GetCurrentProcess(), temp, L"wallpaper.dll",
                                                32, 16, "{}", error);
  if (started || profileAttempts != 1 || error != "Create wallpaper AppContainer (HRESULT -2147023143)" ||
      session.canRetryWithOtherOutput()) {
    std::cerr << "AppContainer creation failure must stop output fallback: " << error << '\n';
    return 2;
  }
  if (session.startComposition({}, GetCurrentProcess(), temp, L"wallpaper.dll", 32, 16, "{}", error) ||
      profileAttempts != 2) {
    std::cerr << "A new selection must retry profile creation\n";
    return 3;
  }
  if (session.startComposition({}, nullptr, temp, L"wallpaper.dll", 32, 16, "{}", error) ||
      !session.canRetryWithOtherOutput() || profileAttempts != 2) {
    std::cerr << "An invalid composition surface must still allow shared output\n";
    return 4;
  }
  // An actual profile with a missing pack fails before the graphics route can
  // matter. Repeating the same staging operation with shared output is futile.
  failProfile = false;
  if (session.startComposition({}, GetCurrentProcess(), temp / "missing-pack", L"wallpaper.dll",
                               32, 16, "{}", error) || profileAttempts != 3 ||
      error.find("Invalid wallpaper directory") == std::string::npos ||
      session.canRetryWithOtherOutput() || session.active()) {
    std::cerr << "Non-graphics launch failure must not permit output fallback: " << error << '\n';
    return 5;
  }
  if (!fs::is_empty(temp)) {
    std::cerr << "Failed worker launch left private staging objects behind\n";
    return 6;
  }
  fs::remove(temp);
}
