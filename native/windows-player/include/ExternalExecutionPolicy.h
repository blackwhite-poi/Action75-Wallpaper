#pragma once
#include "WallpaperTrust.h"
namespace action75 {
// Missing preferences and a failed read have different execution defaults.
struct ExecutionPolicyLookup {
  std::optional<ExternalExecutionChoice> choice;
  bool readable=false;
};
// Persist only a user's explicit choice for one exact content revision.
// App-owned state, protected with user-scope DPAPI (not a defense against an
// arbitrary process already running with the same user's ordinary token).
class ExternalExecutionPolicyStore {
public:
  explicit ExternalExecutionPolicyStore(std::filesystem::path directory);
  ExecutionPolicyLookup lookup(const VerifiedExecutablePack &identity,
                                std::string_view revision) const noexcept;
  bool remember(const VerifiedExecutablePack &identity,std::string_view revision,
                ExternalExecutionMode mode,std::string &error) const noexcept;
private:
  std::filesystem::path directory_;
};
} // namespace action75
