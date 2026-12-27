#include "WallpaperTrust.h"
#include "OfficialWallpaperRegistry.h"
#include "NativePath.h"
#include "AsciiIdentifier.h"

#include <windows.h>
#include <bcrypt.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <map>
#include <limits>
#include <set>
#include <stdexcept>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;
namespace action75 {
namespace {
constexpr size_t MaxEntries = 512, MaxDepth = 12, MaxManifest = 1024 * 1024;
constexpr uint64_t MaxBytes = 128ull << 20;
void require(bool ok) {
  if (!ok)
    throw std::runtime_error("Cannot verify wallpaper identity");
}
struct Close {
  void operator()(HANDLE value) const noexcept { CloseHandle(value); }
};
using Handle = std::unique_ptr<void, Close>;
struct Sha256 {
  BCRYPT_HASH_HANDLE handle = nullptr;
  Sha256() {
    require(BCRYPT_SUCCESS(BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &handle, nullptr, 0,
                                            nullptr, 0, 0)));
  }
  Sha256(const Sha256 &) = delete;
  ~Sha256() { BCryptDestroyHash(handle); }
  void append(const void *data, size_t size) {
    require(size <= (std::numeric_limits<ULONG>::max)());
    if (size)
      require(BCRYPT_SUCCESS(BCryptHashData(handle, static_cast<PUCHAR>(const_cast<void *>(data)),
                                           static_cast<ULONG>(size), 0)));
  }
  void field(std::string_view value) {
    require(value.size() <= (std::numeric_limits<ULONG>::max)());
    const uint32_t length = static_cast<uint32_t>(value.size());
    append(&length, sizeof(length));
    append(value.data(), value.size());
  }
  std::string finish() {
    UCHAR output[32];
    require(BCRYPT_SUCCESS(BCryptFinishHash(handle, output, sizeof(output), 0)));
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    for (const auto value : output) {
      result += hex[value >> 4];
      result += hex[value & 15];
    }
    return result;
  }
};
bool plainName(const std::wstring &name) {
  return !name.empty() && name != L"." && name != L".." &&
         name.find(L'\0') == std::wstring::npos && name.find(L':') == std::wstring::npos &&
         name.back() != L' ' && name.back() != L'.';
}
fs::path plainAbsolute(const fs::path &given) {
  auto text=given.native();
  require(text.find(L'\0')==std::wstring::npos);
  std::replace(text.begin(),text.end(),L'/',L'\\');
  if(text.compare(0,4,LR"(\\?\)")==0)
    text.erase(0,4);
  // A local drive only. No device namespace, redirected network, ADS or
  // relative-drive path may become an ordinary executable route.
  require(text.size()>3 && ((text[0]>=L'A' && text[0]<=L'Z') ||
          (text[0]>=L'a' && text[0]<=L'z')) && text[1]==L':' && text[2]==L'\\');
  if(text.back()==L'\\') text.pop_back();
  require(text.size()>3);
  for(size_t begin=3,end=0; begin<text.size(); begin=end+1) {
    end=text.find(L'\\',begin);
    if(end==std::wstring::npos) end=text.size();
    require(plainName(text.substr(begin,end-begin)));
  }
  const auto type=GetDriveTypeW(text.substr(0,3).c_str());
  require(type==DRIVE_FIXED || type==DRIVE_REMOVABLE);
  return fs::path(LR"(\\?\)"+text);
}
Handle openPlain(const fs::path &path, bool directory, BY_HANDLE_FILE_INFORMATION &info) {
  HANDLE raw = CreateFileW(path.c_str(), directory ? FILE_READ_ATTRIBUTES : GENERIC_READ,
                           directory ? FILE_SHARE_READ | FILE_SHARE_WRITE : FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT |
                               (directory ? FILE_FLAG_BACKUP_SEMANTICS : FILE_FLAG_SEQUENTIAL_SCAN),
                           nullptr);
  require(raw != INVALID_HANDLE_VALUE);
  Handle handle(raw);
  require(GetFileType(raw) == FILE_TYPE_DISK && GetFileInformationByHandle(raw, &info));
  require(!(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE)));
  require(bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == directory);
  require(directory || info.nNumberOfLinks == 1);
  return handle;
}
void pinParents(const fs::path &root, std::vector<Handle> &locks) {
  BY_HANDLE_FILE_INFORMATION info{};
  const auto &path = root.native();
  for (auto end = path.find(L'\\', 7); end != std::wstring::npos; end = path.find(L'\\', end+1)) {
    require(locks.size() < 256);
    locks.push_back(openPlain(path.substr(0,end), true, info));
  }
  locks.push_back(openPlain(root, true, info));
}
void noAdditionalStreams(const fs::path &path) {
  WIN32_FIND_STREAM_DATA stream{};
  auto search = FindFirstStreamW(path.c_str(), FindStreamInfoStandard, &stream, 0);
  if (search == INVALID_HANDLE_VALUE) {
    // Unsupported on filesystems without streams: no named stream to bind.
    const auto error = GetLastError();
    require(error == ERROR_INVALID_FUNCTION || error == ERROR_NOT_SUPPORTED);
    return;
  }
  bool onlyData = std::wstring_view(stream.cStreamName) == L"::$DATA";
  if (FindNextStreamW(search, &stream))
    onlyData = false;
  else
    onlyData = onlyData && GetLastError() == ERROR_HANDLE_EOF;
  FindClose(search);
  require(onlyData);
}
using Tree = std::map<std::string,std::string>;
struct CaseInsensitive {
  bool operator()(const std::wstring &left,const std::wstring &right) const noexcept {
    return CompareStringOrdinal(left.c_str(), static_cast<int>(left.size()), right.c_str(),
                                static_cast<int>(right.size()), TRUE) == CSTR_LESS_THAN;
  }
};
Tree enumerate(const fs::path &root) {
  Tree entries;
  std::set<std::wstring,CaseInsensitive> caseNames;
  for (fs::recursive_directory_iterator it(root), end; it != end; ++it) {
    require(static_cast<size_t>(it.depth()) < MaxDepth && entries.size() < MaxEntries);
    const auto &path = it->path();
    require(plainName(path.filename().native()));
    const auto relative = path.lexically_relative(root);
    require(!relative.empty() && !relative.has_root_path() && *relative.begin() != L"..");
    require(caseNames.emplace(relative.generic_wstring()).second);
    const auto attributes = GetFileAttributesW(path.c_str());
    require(attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT));
    const auto inserted = entries.emplace(relative.generic_u8string(),
                              attributes & FILE_ATTRIBUTE_DIRECTORY ? "directory" : "");
    require(inserted.second);
  }
  require(!entries.empty());
  return entries;
}
Tree pinTree(const fs::path &root, std::vector<Handle> &locks, std::string &manifest) {
  pinParents(root,locks);
  // Keep each directory pinned before opening its descendants; sorted paths
  // ensure each ancestor is visited before its child.
  auto tree=enumerate(root);
  uint64_t total = 0;
  BY_HANDLE_FILE_INFORMATION info{};
  std::array<char,65536> buffer;
  for (auto &[relative, hash] : tree) {
    auto path = root / fs::u8path(relative);
    path.make_preferred();
    const bool directory = hash == "directory";
    locks.push_back(openPlain(path,directory,info));
    if (directory) continue;
    noAdditionalStreams(path);
    const uint64_t size=(uint64_t(info.nFileSizeHigh)<<32)|info.nFileSizeLow;
    require(size <= MaxBytes-total);
    total+=size;
    if (relative == "manifest.json")
      require(size <= MaxManifest);
    Sha256 sha;
    uint64_t remaining = size;
    for (;;) {
      DWORD count=0;
      require(ReadFile(locks.back().get(),buffer.data(),static_cast<DWORD>(buffer.size()),&count,nullptr) &&
              count<=remaining);
      if (!count) break;
      remaining-=count;
      sha.append(buffer.data(),count);
      if(relative=="manifest.json")
        manifest.append(buffer.data(),count);
    }
    require(remaining == 0);
    hash=sha.finish();
  }
  // Reject an entry added/removed or type-changed while locks were acquired.
  // Staging allows only a fresh host-created private tree. The worker checks
  // that same tree independently and uses System32-only dependency search.
  const auto after=enumerate(root);
  require(after.size()==tree.size());
  for(const auto &[path,type]:after) {
    const auto found=tree.find(path);
    require(found!=tree.end() && ((type=="directory")== (found->second=="directory")));
  }
  return tree;
}
const json &registryData() {
  static const auto registry=json::parse(OfficialWallpaperRegistry);
  require(registry.at("version")==2);
  return registry;
}
enum class Review { External, Release, Reusable };
Review reviewed(const Tree &tree,std::string_view id,std::string_view module,
                int abi,std::string_view renderer) {
  for(const auto &record:registryData().at("records")) {
    if(record.at("id").get_ref<const std::string &>()!=id ||
       record.at("entry").get_ref<const std::string &>()!=module ||
       record.at("abi")!=abi || record.at("renderer").get_ref<const std::string &>()!=renderer)
      continue;
    const auto &files=record.at("files"), &directories=record.at("directories");
    if(!files.is_object() || !directories.is_array() || files.size()+directories.size()!=tree.size())
      continue;
    if(std::all_of(tree.begin(),tree.end(),[&](const auto &item){
      if(item.second=="directory")
        return std::find(directories.begin(),directories.end(),item.first)!=directories.end();
      const auto found=files.find(item.first);
      return found!=files.end() && *found==item.second;
    })) return record.at("route")=="builtinReusable" ? Review::Reusable : Review::Release;
  }
  return Review::External;
}
} // namespace
struct VerifiedExecutablePack::Impl {
  fs::path root;
  std::string id,digest,module,moduleDigest;
  bool official=false,builtin=false,ordinaryDefault=false;
  std::vector<Handle> locks;
};
VerifiedExecutablePack::VerifiedExecutablePack() noexcept=default;
VerifiedExecutablePack::~VerifiedExecutablePack()=default;
VerifiedExecutablePack::VerifiedExecutablePack(VerifiedExecutablePack&&) noexcept=default;
VerifiedExecutablePack& VerifiedExecutablePack::operator=(VerifiedExecutablePack&&) noexcept=default;
VerifiedExecutablePack::operator bool() const noexcept {return bool(impl_);}
bool VerifiedExecutablePack::isOfficial() const noexcept {return impl_ && impl_->official;}
bool VerifiedExecutablePack::isBuiltin() const noexcept {return impl_ && impl_->builtin;}
bool VerifiedExecutablePack::hasOrdinaryDefault() const noexcept {return impl_ && impl_->ordinaryDefault;}
std::string_view VerifiedExecutablePack::id() const noexcept {return impl_?impl_->id:std::string_view{};}
std::string_view VerifiedExecutablePack::digest() const noexcept {return impl_?impl_->digest:std::string_view{};}
std::string_view VerifiedExecutablePack::moduleName() const noexcept {return impl_?impl_->module:std::string_view{};}
std::string_view VerifiedExecutablePack::moduleDigest() const noexcept {return impl_?impl_->moduleDigest:std::string_view{};}
const fs::path &VerifiedExecutablePack::root() const noexcept {
  static const fs::path empty;
  return impl_?impl_->root:empty;
}
VerifiedExecutablePack inspectExecutablePack(const fs::path &root,const fs::path &module) noexcept {
  try {
    VerifiedExecutablePack result;
    auto proof=std::make_unique<VerifiedExecutablePack::Impl>();
    proof->root=plainAbsolute(root);
    const auto path=plainAbsolute(module.is_absolute()?module:root/module);
    const auto entry=path.lexically_relative(proof->root);
    require(!entry.empty() && !entry.has_root_path() && *entry.begin()!=L".." &&
            _wcsicmp(entry.extension().c_str(),L".dll")==0);
    proof->module=entry.generic_u8string();
    std::string manifest;
    const auto tree=pinTree(proof->root,proof->locks,manifest);
    const auto selected=tree.find(proof->module);
    require(selected!=tree.end() && validExecutionDigest(selected->second));
    proof->moduleDigest=selected->second;
    const auto doc=json::parse(manifest);
    proof->id=doc.at("id").get<std::string>();
    require(validAsciiIdentifier(proof->id,128));
    // Manifest bytes bind the actual selected executable path. Alternate
    // renderer manifests are treated as external even if they name an old ID.
    if(doc.value("kind",std::string{})=="native" && doc.value("entry",std::string{})==proof->module) {
      const auto review=reviewed(tree,proof->id,proof->module,doc.value("abi",0),
                                 doc.value("renderer",std::string{"d3d11"}));
      proof->official=review!=Review::External;
      proof->builtin=review==Review::Reusable;
    }
    Sha256 sha;
    sha.field("Action75.ExecutablePack.v1");
    sha.field(proof->module);
    for (const auto &[name,hash]:tree) {
      sha.field(name);
      sha.field(hash);
    }
    proof->digest=sha.finish();
    // This compiled catalog contains package digests, never paths or local
    // choices. The digest binds the selected module and the complete locked
    // tree, including the original manifest, assets and directory names.
    const auto &defaults=registryData().at("ordinaryDefaults");
    const auto approved=defaults.find(proof->digest);
    proof->ordinaryDefault=proof->official ||
        (approved!=defaults.end() && *approved==proof->id);
    result.impl_=std::move(proof);
    return result;
  } catch (...) {
    return {};
  }
}
VerifiedExecutablePack verifyOfficialPack(const fs::path &root,const fs::path &module) noexcept {
  auto result=inspectExecutablePack(root,module);
  if (!result.isOfficial()) return {};
  return result;
}
ExecutableRoute decideExecutableRoute(const VerifiedExecutablePack &identity,std::string_view revision,
                                       const std::optional<ExternalExecutionChoice>&choice,
                                       bool releaseOrigin) noexcept {
  if(!identity) return ExecutableRoute::Reject;
  const bool exact=!revision.empty() && choice && choice->id==identity.id() &&
                   choice->digest==identity.digest() && choice->revision==revision;
  if(releaseOrigin && identity.isBuiltin()) return ExecutableRoute::Builtin;
  if(exact && choice->mode==ExternalExecutionMode::Sandbox) return ExecutableRoute::ExternalSandbox;
  if(releaseOrigin && identity.isOfficial()) return ExecutableRoute::OfficialOrdinary;
  if(!exact) return ExecutableRoute::NeedsDecision;
  if(choice->mode==ExternalExecutionMode::Ordinary) return ExecutableRoute::ExternalOrdinary;
  return ExecutableRoute::Reject;
}
std::string sha256Text(std::string_view text) {
  Sha256 hash;hash.append(text.data(),text.size());return hash.finish();
}
bool validExecutionDigest(std::string_view digest) noexcept {
  return digest.size()==64 && std::all_of(digest.begin(),digest.end(),[](char c){
    return (c>='0'&&c<='9')||(c>='a'&&c<='f');
  });
}
} // namespace action75
