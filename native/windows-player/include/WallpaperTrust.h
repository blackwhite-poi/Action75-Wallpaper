#pragma once
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace action75 {
// A whole executable package's exact identity and read leases. Callers keep
// this move-only proof alive until the private staged copy is verified and
// throughout the loaded stage's lifetime. Imported content cannot mint a
// built-in grant; isOfficial() is only a release content match; isBuiltin() is the audited
// reusable Atlas subset.
class VerifiedExecutablePack {
public:
  VerifiedExecutablePack() noexcept;
  ~VerifiedExecutablePack();
  VerifiedExecutablePack(VerifiedExecutablePack &&) noexcept;
  VerifiedExecutablePack &operator=(VerifiedExecutablePack &&) noexcept;
  VerifiedExecutablePack(const VerifiedExecutablePack &) = delete;
  VerifiedExecutablePack &operator=(const VerifiedExecutablePack &) = delete;
  explicit operator bool() const noexcept;
  bool isOfficial() const noexcept;
  bool isBuiltin() const noexcept;
  // An approved distribution can default to a fresh ordinary worker. This
  // never grants the installed-release route or pooled worker privileges.
  bool hasOrdinaryDefault() const noexcept;
  std::string_view id() const noexcept;
  std::string_view digest() const noexcept;
  std::string_view moduleName() const noexcept;
  std::string_view moduleDigest() const noexcept;
  const std::filesystem::path &root() const noexcept;
private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  friend VerifiedExecutablePack inspectExecutablePack(const std::filesystem::path &,
                                                       const std::filesystem::path &) noexcept;
};
VerifiedExecutablePack inspectExecutablePack(const std::filesystem::path &root,
                                              const std::filesystem::path &module) noexcept;
VerifiedExecutablePack verifyOfficialPack(const std::filesystem::path &root,
                                         const std::filesystem::path &module) noexcept;

enum class ExternalExecutionMode { Sandbox, Ordinary };
enum class ExecutableRoute { Builtin, OfficialOrdinary, ExternalSandbox, ExternalOrdinary, NeedsDecision, Reject, DataOnly };
struct ExternalExecutionChoice {
  std::string id, digest, revision;
  ExternalExecutionMode mode = ExternalExecutionMode::Sandbox;
};
ExecutableRoute decideExecutableRoute(const VerifiedExecutablePack &identity, std::string_view revision,
                                       const std::optional<ExternalExecutionChoice> &choice,
                                       bool releaseOrigin = false) noexcept;
std::string sha256Text(std::string_view text);
bool validExecutionDigest(std::string_view digest) noexcept;
} // namespace action75
