#pragma once
#include "NativePath.h"
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <iterator>
#include <map>
#include <set>
#include <stdexcept>

namespace action75::detail {
namespace fs=std::filesystem;

// A directory handle does not prevent the creation of new children. Only
// references to this selection's inspected and still-pinned entries may be
// passed to the compiled passive scene loader.
class BuiltInDataPins {
public:
  explicit BuiltInDataPins(const fs::path& root):root_((root.is_absolute()?root:fs::absolute(root)).lexically_normal()){}
  BuiltInDataPins(const BuiltInDataPins&)=delete;
  BuiltInDataPins& operator=(const BuiltInDataPins&)=delete;
  ~BuiltInDataPins(){for(const auto& [path,pin]:entries_)if(pin.handle)CloseHandle(pin.handle);}
  void release(HANDLE h) noexcept {
    const auto it=std::find_if(entries_.begin(),entries_.end(),[&](const auto& item){return item.second.handle==h;});
    if(it!=entries_.end()){CloseHandle(it->second.handle);entries_.erase(it);}
  }
  HANDLE verifyTree(const fs::path& media) {
    // Source may be a large media revision. Keep read-only handles through
    // the scene lifetime instead of duplicating it in synchronous selection.
    canonicalRoot_=nativeAbsolutePath(fs::canonical(root_));
    require(_wcsicmp(canonicalRoot_.c_str(),comparisonPath(root_).c_str())==0,
      "Data root resolves outside its selected path");
    add(root_,true);
    regular(root_,true);
    std::size_t entries=0;
    std::uint64_t bytes=0;
    HANDLE mediaPin=nullptr;
    static const std::set<std::wstring> suffixes{L".json",L".png",L".jpg",L".jpeg",L".md",L".txt",
        L".efk",L".efkmat",L".efkefc",L".efkmodel",L".efkcurve",L".wav"};
    for(const auto& i:fs::recursive_directory_iterator(root_)){
      require(++entries<=512,"Too many data wallpaper resources");
      const bool dir=i.is_directory();regular(i.path(),dir);
      std::uint64_t fileBytes=0;
      const auto pin=add(i.path(),dir,&fileBytes);if(dir)continue;
      if(!media.empty()&&_wcsicmp(i.path().c_str(),media.c_str())==0){
        require(!mediaPin,"Ambiguous data media asset");mediaPin=pin;
      }
      else {
        require(fileBytes<=64ull*1024*1024,"Data asset exceeds file budget");
        bytes+=fileBytes;require(bytes<=128ull*1024*1024,"Data assets exceed package budget");
        auto ext=i.path().extension().wstring();std::transform(ext.begin(),ext.end(),ext.begin(),::towlower);
        const auto name=i.path().filename().wstring();
        require(suffixes.count(ext)||name==L"LICENSE"||name==L"COPYING","Executable or unsupported data asset");
      }
      char magic[2]{};DWORD read=0;
      require(ReadFile(pin,magic,sizeof(magic),&read,nullptr)!=FALSE,"Unreadable data asset");
      require(!(read==sizeof(magic)&&magic[0]=='M'&&magic[1]=='Z'),"Native executable is not a data asset");
    }
    require(media.empty()||mediaPin,"Media asset was not verified");
    return mediaPin;
  }
  void requireFile(const fs::path& file) const {
    // Do not collapse ".." before checking the intervening directories:
    // a new alias created after enumeration must not become an approved path.
    // All scene and dependency callers supply absolute paths under root_.
    // MSVC's absolute() calls GetFullPathNameW even for absolute input,
    // collapsing an unverified intermediate directory before this check.
    require(file.is_absolute(),"Data asset was not verified");
    auto it=file.begin();
    for(const auto& part:root_){
      require(it!=file.end()&&*it==part,"Data asset was not verified");
      ++it;
    }
    auto current=root_;
    for(;it!=file.end();++it){
      if(*it==L".")continue;
      if(*it==L".."){
        require(current!=root_,"Data asset was not verified");
        current=current.parent_path();continue;
      }
      current/=*it;
      const bool directory=std::next(it)!=file.end();
      requireEntry(current,directory);
      if(!directory)return;
    }
    throw std::runtime_error("Data asset was not verified");
  }
private:
  struct Pin {HANDLE handle=nullptr;bool directory=false;};
  fs::path root_,canonicalRoot_;
  std::map<fs::path,Pin> entries_;
  static void require(bool ok,const char* error){if(!ok)throw std::runtime_error(error);}
  static void regular(const fs::path& path,bool directory){
    const auto attrs=GetFileAttributesW(path.c_str());
    require(attrs!=INVALID_FILE_ATTRIBUTES&&!(attrs&FILE_ATTRIBUTE_REPARSE_POINT)&&
      bool(attrs&FILE_ATTRIBUTE_DIRECTORY)==directory,"Invalid data wallpaper asset");
  }
  HANDLE add(const fs::path& path,bool directory,std::uint64_t* fileBytes=nullptr){
    // Allocate the map entry before acquiring its handle, so an allocation
    // failure cannot leak a newly acquired pin.
    const auto [it,inserted]=entries_.emplace(nativeAbsolutePath(path),Pin{nullptr,directory});
    require(inserted,"Ambiguous data asset path");
    const auto h=CreateFileW(path.c_str(),directory?FILE_READ_ATTRIBUTES:GENERIC_READ,FILE_SHARE_READ,
      nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT|(directory?FILE_FLAG_BACKUP_SEMANTICS:0),nullptr);
    require(h!=INVALID_HANDLE_VALUE,"Data asset is unavailable or changed");
    it->second.handle=h;
    BY_HANDLE_FILE_INFORMATION info{};
    require(GetFileInformationByHandle(h,&info)&&!(info.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)&&
      bool(info.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)==directory&&(directory||info.nNumberOfLinks==1),
      "Unsafe data asset handle");
    if(fileBytes)*fileBytes=(std::uint64_t{info.nFileSizeHigh}<<32)|info.nFileSizeLow;
    return h;
  }
  void requireEntry(const fs::path& path,bool directory) const {
    auto it=entries_.find(nativeAbsolutePath(path));
    if(it==entries_.end()){
      // Most authored paths match enumeration exactly. Resolve legitimate
      // case-insensitive spelling only on a miss; no reparse alias is accepted.
      regular(path,directory);
      const auto relative=nativeAbsolutePath(fs::canonical(path)).lexically_relative(canonicalRoot_);
      require(!relative.empty()&&*relative.begin()!=L"..","Data asset was not verified");
      it=entries_.find(nativeAbsolutePath(root_/relative));
    }
    require(it!=entries_.end()&&it->second.handle&&it->second.directory==directory,
      "Data asset was not verified");
  }
};
} // namespace action75::detail
