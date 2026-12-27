#pragma once
#include "WallpaperCatalog.h"
#include "WallpaperTrust.h"
#include <nlohmann/json.hpp>

namespace action75 {
// Only this player-side authority translates a current catalog/trial package
// into a worker route. The session independently verifies staged bytes again.
struct ExecutableLaunch {
  ExecutableRoute route = ExecutableRoute::Reject;
  std::string packId,digest,revision,error;
};
ExecutableLaunch resolveExecutableLaunch(const Pack &pack,
                                          const std::filesystem::path &installationRoot,
                                          const std::filesystem::path &policyStateDir,
                                          std::string_view trialRevision = {});
nlohmann::json executionPolicyDescriptor(const ExecutableLaunch &launch);
// Select the actual managed trial stage, not a caller-named catalog alias.
std::string validateExecutionTrialDirectory(const std::filesystem::path &installationRoot,
                                              const std::filesystem::path &trialDirectory);
// Offline and online callers share this exact read/commit procedure. The
// caller protects active playback against mode changes and process identity.
nlohmann::json executionPolicyCommand(const nlohmann::json &request,
                                       const std::filesystem::path &installationRoot,
                                       const std::filesystem::path &policyStateDir);
} // namespace action75
