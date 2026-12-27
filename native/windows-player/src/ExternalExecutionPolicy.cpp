#include "ExternalExecutionPolicy.h"
#include "NativePath.h"
#include "AsciiIdentifier.h"

#include <windows.h>
#include <wincrypt.h>
#include <objbase.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>
#include <set>
#include <stdexcept>
#include <vector>

namespace action75 {
namespace {
namespace fs=std::filesystem;
using json=nlohmann::json;
constexpr size_t MaxFile=512*1024,MaxRecords=256,MaxRevision=256;
constexpr char Signature[]="Action75ExecutionPolicy.v1";
constexpr char Entropy[]="Action75 explicit external executable decision v1";
constexpr wchar_t PolicyFile[]=L"execution-policy.v1.dat";
constexpr wchar_t LockFile[]=L"execution-policy.v1.lock";
using Bytes=std::vector<unsigned char>;
struct Close {void operator()(HANDLE h) const noexcept {CloseHandle(h);}};
using Handle=std::unique_ptr<void,Close>;
struct LocalFreeBytes {void operator()(void *p) const noexcept {LocalFree(p);}};
void require(bool good,const char *error) {
  if(!good) throw std::runtime_error(error);
}
bool validRevision(std::string_view revision) {
  return !revision.empty() && revision.size()<=MaxRevision &&
    std::all_of(revision.begin(),revision.end(),[](unsigned char c){
      return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'||c=='_'||c==':'||c=='@';
    });
}
bool validFile(HANDLE file) {
  BY_HANDLE_FILE_INFORMATION info{};
  return GetFileType(file)==FILE_TYPE_DISK && GetFileInformationByHandle(file,&info) &&
    !(info.dwFileAttributes&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_DEVICE)) &&
    info.nNumberOfLinks==1;
}
struct PinnedDirectory {
  fs::path path;
  std::vector<Handle> handles;
};
PinnedDirectory pinDirectory(const fs::path &path,bool create) {
  auto text=path.native();
  require(text.find(L'\0')==std::wstring::npos,"Invalid execution policy directory");
  std::replace(text.begin(),text.end(),L'/',L'\\');
  if(text.compare(0,4,LR"(\\?\)")==0) text.erase(0,4);
  require(text.size()>3 && ((text[0]>=L'A'&&text[0]<=L'Z')||(text[0]>=L'a'&&text[0]<=L'z')) &&
          text[1]==L':'&&text[2]==L'\\',"Execution policy requires a local state directory");
  if(text.back()==L'\\') text.pop_back();
  require(text.size()>3,"Execution policy requires a private state directory");
  PinnedDirectory result{fs::path(LR"(\\?\)"+text),{}};
  size_t begin=3;
  for(size_t end=0;begin<text.size();begin=end+1) {
    end=text.find(L'\\',begin);
    if(end==std::wstring::npos) end=text.size();
    const auto name=text.substr(begin,end-begin);
    require(!name.empty()&&name!=L"."&&name!=L".."&&name.back()!=L' '&&name.back()!=L'.'&&
            name.find(L':')==std::wstring::npos,"Invalid execution policy directory");
    const auto current=LR"(\\?\)"+text.substr(0,end);
    auto handle=CreateFileW(current.c_str(),FILE_READ_ATTRIBUTES,
                             FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,
                             FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_BACKUP_SEMANTICS,nullptr);
    if(handle==INVALID_HANDLE_VALUE && GetLastError()==ERROR_FILE_NOT_FOUND && create) {
      require(CreateDirectoryW(current.c_str(),nullptr)||GetLastError()==ERROR_ALREADY_EXISTS,
              "Cannot create execution policy directory");
      handle=CreateFileW(current.c_str(),FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE,
                         nullptr,OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_BACKUP_SEMANTICS,nullptr);
    }
    require(handle!=INVALID_HANDLE_VALUE,"Cannot open execution policy directory");
    Handle pinned(handle);
    BY_HANDLE_FILE_INFORMATION info{};
    require(GetFileInformationByHandle(handle,&info)&&
            (info.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)&&
            !(info.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT),
            "Execution policy directory is redirected");
    result.handles.push_back(std::move(pinned));
  }
  return result;
}
Bytes readPolicy(const fs::path &path) {
  const auto raw=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
  if(raw==INVALID_HANDLE_VALUE && GetLastError()==ERROR_FILE_NOT_FOUND) return {};
  require(raw!=INVALID_HANDLE_VALUE,"Cannot open execution policy");
  Handle file(raw);
  require(validFile(raw),"Execution policy is not a plain file");
  LARGE_INTEGER length{};
  require(GetFileSizeEx(raw,&length)&&length.QuadPart>0&&length.QuadPart<=MaxFile,"Invalid execution policy size");
  Bytes bytes(static_cast<size_t>(length.QuadPart));
  DWORD read=0;
  require(ReadFile(raw,bytes.data(),static_cast<DWORD>(bytes.size()),&read,nullptr)&&read==bytes.size(),
          "Cannot read execution policy");
  return bytes;
}
DATA_BLOB entropy() {
  return {static_cast<DWORD>(sizeof(Entropy)-1),
          reinterpret_cast<BYTE*>(const_cast<char*>(Entropy))};
}
json decrypt(const Bytes &bytes) {
  if(bytes.empty()) return {{"version",1},{"choices",json::array()}};
  require(bytes.size()>sizeof(Signature)-1 &&
        std::equal(Signature,Signature+sizeof(Signature)-1,bytes.begin()),"Unknown execution policy format");
  DATA_BLOB input{static_cast<DWORD>(bytes.size()-(sizeof(Signature)-1)),
                 const_cast<BYTE*>(bytes.data()+sizeof(Signature)-1)};
  DATA_BLOB output{},extra=entropy();
  require(CryptUnprotectData(&input,nullptr,&extra,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&output),
          "Execution policy authentication failed");
  std::unique_ptr<void,LocalFreeBytes> guard(output.pbData);
  require(output.cbData<=MaxFile,"Execution policy exceeds limit");
  return json::parse(output.pbData,output.pbData+output.cbData);
}
Bytes encrypt(const json &document) {
  const auto text=document.dump();
  require(text.size()<=MaxFile/2,"Execution policy exceeds limit");
  DATA_BLOB input{static_cast<DWORD>(text.size()), reinterpret_cast<BYTE*>(const_cast<char*>(text.data()))};
  DATA_BLOB output{},extra=entropy();
  require(CryptProtectData(&input,L"Action75 external executable choices",&extra,nullptr,nullptr,
                            CRYPTPROTECT_UI_FORBIDDEN,&output),"Cannot protect execution policy");
  std::unique_ptr<void,LocalFreeBytes> guard(output.pbData);
  require(output.cbData<MaxFile-sizeof(Signature),"Execution policy exceeds limit");
  Bytes bytes(Signature,Signature+sizeof(Signature)-1);
  bytes.insert(bytes.end(),output.pbData,output.pbData+output.cbData);
  return bytes;
}
std::vector<ExternalExecutionChoice> load(const fs::path &path) {
  const auto document=decrypt(readPolicy(path));
  require(document.is_object()&&document.size()==2&&document.at("version")==1&&
          document.at("choices").is_array()&&document.at("choices").size()<=MaxRecords,
          "Invalid execution policy records");
  std::set<std::pair<std::string,std::string>> seen;
  std::vector<ExternalExecutionChoice> choices;
  for(const auto &row:document.at("choices")) {
    require(row.is_object()&&row.size()==4,"Invalid execution policy record");
    auto id=row.at("id").get<std::string>(), digest=row.at("digest").get<std::string>(),
         revision=row.at("revision").get<std::string>(), mode=row.at("mode").get<std::string>();
    require(validAsciiIdentifier(id,128)&&validExecutionDigest(digest)&&validRevision(revision)&&
            (mode=="ordinary"||mode=="sandbox")&&seen.emplace(id,revision).second,
            "Invalid execution policy fields");
    choices.push_back({std::move(id),std::move(digest),std::move(revision),
      mode=="ordinary"?ExternalExecutionMode::Ordinary:ExternalExecutionMode::Sandbox});
  }
  return choices;
}
Handle lock(const fs::path &directory) {
  const auto path=directory/LockFile;
  const auto deadline=GetTickCount64()+2000;
  for (;;) {
    auto raw=CreateFileW(path.c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,OPEN_ALWAYS,
                         FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    if(raw!=INVALID_HANDLE_VALUE) {
      Handle result(raw);
      require(validFile(raw),"Execution policy lock is redirected");
      return result;
    }
    if(GetLastError()!=ERROR_SHARING_VIOLATION||GetTickCount64()>=deadline)
      throw std::runtime_error("Execution policy is busy");
    Sleep(20);
  }
}
void save(const fs::path &directory,const std::vector<ExternalExecutionChoice> &choices) {
  json rows=json::array();
  for(const auto &choice:choices) rows.push_back({{"id",choice.id},{"digest",choice.digest},
    {"revision",choice.revision},{"mode",choice.mode==ExternalExecutionMode::Ordinary?"ordinary":"sandbox"}});
  const auto bytes=encrypt({{"version",1},{"choices",std::move(rows)}});
  GUID guid{};
  require(SUCCEEDED(CoCreateGuid(&guid)),"Cannot create execution policy identity");
  wchar_t name[64]{};
  require(StringFromGUID2(guid,name,64)>0,"Cannot format execution policy identity");
  const auto temp=directory/(std::wstring(L".execution-policy-")+name+L".tmp");
  const auto target=directory/PolicyFile;
  auto raw=CreateFileW(temp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,
                       FILE_ATTRIBUTE_NORMAL|FILE_FLAG_WRITE_THROUGH,nullptr);
  require(raw!=INVALID_HANDLE_VALUE,"Cannot create execution policy");
  Handle file(raw);
  try {
    DWORD written=0;
    require(validFile(raw)&&WriteFile(raw,bytes.data(),static_cast<DWORD>(bytes.size()),&written,nullptr)&&
            written==bytes.size()&&FlushFileBuffers(raw),"Cannot write execution policy");
    file.reset();
    // Existing target must be an ordinary file, including corrupt versions.
    // A malicious symlink/hardlink is rejected rather than replaced.
    auto old=CreateFileW(target.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,
                         FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    if(old!=INVALID_HANDLE_VALUE) {
      Handle existing(old);
      require(validFile(old),"Execution policy target is redirected");
    } else {
      require(GetLastError()==ERROR_FILE_NOT_FOUND,"Cannot inspect execution policy target");
    }
    require(MoveFileExW(temp.c_str(),target.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH),
            "Cannot commit execution policy");
  } catch (...) {
    file.reset();
    DeleteFileW(temp.c_str());
    throw;
  }
}
} // namespace
ExternalExecutionPolicyStore::ExternalExecutionPolicyStore(fs::path directory):directory_(std::move(directory)) {}
ExecutionPolicyLookup ExternalExecutionPolicyStore::lookup(
    const VerifiedExecutablePack &identity,std::string_view revision) const noexcept {
  if(!identity||!validRevision(revision)) return {};
  try {
    const auto dir=pinDirectory(directory_,false);
    for(const auto &choice:load(dir.path/PolicyFile)) {
      if(choice.id==identity.id()&&choice.digest==identity.digest()&&choice.revision==revision)
        return {choice,true};
    }
    return {std::nullopt,true};
  } catch (...) { return {}; }
}
bool ExternalExecutionPolicyStore::remember(const VerifiedExecutablePack &identity,std::string_view revision,
                                              ExternalExecutionMode mode,std::string &error) const noexcept {
  try {
    require(bool(identity)&&validAsciiIdentifier(identity.id(),128)&&validExecutionDigest(identity.digest())&&validRevision(revision)&&
            (mode==ExternalExecutionMode::Ordinary||mode==ExternalExecutionMode::Sandbox),
            "Invalid executable revision or mode");
    const auto dir=pinDirectory(directory_,true);
    const auto held=lock(dir.path);
    std::vector<ExternalExecutionChoice> choices;
    try { choices=load(dir.path/PolicyFile); }
    catch (...) {
      // A corrupted or forged file authorizes nothing. Only this freshly
      // confirmed revision may reconstruct the store; no old choices survive.
    }
    choices.erase(std::remove_if(choices.begin(),choices.end(),[&](const auto &choice){
      return choice.id==identity.id()&&choice.revision==revision;
    }),choices.end());
    if(choices.size()>=MaxRecords) choices.erase(choices.begin());
    choices.push_back({std::string(identity.id()),std::string(identity.digest()),std::string(revision),mode});
    save(dir.path,choices);
    error.clear();
    return true;
  } catch(const std::exception &e) {
    error=e.what();
  } catch(...) {error="Cannot commit execution policy";}
  return false;
}
} // namespace action75
