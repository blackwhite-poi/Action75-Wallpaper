#include "BuiltInDataPins.h"
#include <objbase.h>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace fs=std::filesystem;
using action75::detail::BuiltInDataPins;
void require(bool ok,const char* reason){if(!ok)throw std::runtime_error(reason);}
struct Temp {
  fs::path root;
  Temp(){
    GUID id{};
    require(SUCCEEDED(CoCreateGuid(&id)),"temporary identity");
    wchar_t name[64]{};
    require(StringFromGUID2(id,name,64)>0,"temporary name");
    root=fs::temp_directory_path()/(std::wstring(L"Action75DataPinsTest-")+name);
    require(fs::create_directory(root),"temporary directory");
  }
  ~Temp(){std::error_code ec;fs::remove_all(root,ec);}
};
void write(const fs::path& path,const char* text){
  std::ofstream out(path,std::ios::binary);
  require(bool(out),"open fixture");
  out<<text;require(bool(out),"write fixture");
}
template<class F>void denied(F callback,const char* label){
  try{callback();}catch(const std::runtime_error&){return;}
  throw std::runtime_error(label);
}
void test(const fs::path& root){
  fs::create_directory(root/L"Effects");
  fs::create_directory(root/L"Texture");
  write(root/L"Effects"/L"frame.efkefc","test effect");
  write(root/L"Texture"/L"alpha.png","test asset");
  write(root/L"image.png","media");
  write(root/L"empty.txt","");
  write(root/L"short.txt","M");

  BuiltInDataPins pins(root);
  const auto media=pins.verifyTree(root/L"image.png");
  require(media!=nullptr,"designated media pinned");
  pins.requireFile(root/L"Effects"/L"frame.efkefc");
  pins.requireFile(root/L"Effects"/L".."/L"Texture"/L"alpha.png");
  pins.requireFile(root/L"Texture"/L"." /L"alpha.png");
  denied([&]{pins.requireFile(fs::path(L"Texture")/L"alpha.png");},"relative path lacked approved root");
  denied([&]{pins.requireFile(root/L".." /root.filename()/L"Texture"/L"alpha.png");},"reference left approved root");
  pins.requireFile(root/L"empty.txt");
  pins.requireFile(root/L"short.txt");
  // On a normal case-insensitive Windows directory, retain authored spelling
  // flexibility; on a case-sensitive directory the alternate path does not exist.
  if(fs::is_regular_file(root/L"texture"/L"ALPHA.PNG"))
    pins.requireFile(root/L"texture"/L"ALPHA.PNG");

  // Deterministic scheduling: dependency appears after enumeration completed.
  // The previous dataAsset predicate (regular/no-reparse) accepts this path.
  // No executable payload: the text starts with a synthetic MZ signature.
  const auto late=root/L"Texture"/L"late.png";
  write(late,"MZlate unverified fixture");
  const auto attrs=GetFileAttributesW(late.c_str());
  require(attrs!=INVALID_FILE_ATTRIBUTES&&!(attrs&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY)),
      "negative fixture must satisfy old regular-file check");
  denied([&]{pins.requireFile(late);},"late dependency escaped membership");
  denied([&]{pins.requireFile(root/L"Effects"/L".."/L"Texture"/L"late.png");},"late relative escaped membership");
  fs::create_directory(root/L"Late");
  write(root/L"Late"/L"data.txt","benign new asset");
  denied([&]{pins.requireFile(root/L"Late"/L"data.txt");},"new directory escaped membership");
  denied([&]{pins.requireFile(root/L"Late"/L".."/L"Texture"/L"alpha.png");},"unverified intermediate directory was collapsed");
  denied([&]{pins.requireFile(root/L"Absent"/L".."/L"Texture"/L"alpha.png");},"nonexistent intermediate directory was collapsed");

  auto locked=CreateFileW((root/L"Texture"/L"alpha.png").c_str(),GENERIC_WRITE,
                           FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,0,nullptr);
  require(locked==INVALID_HANDLE_VALUE,"existing pin must deny writes");
  require(!DeleteFileW((root/L"Texture"/L"alpha.png").c_str()),"existing pin must deny deletion");

  // Immutable image upload retires only its own source pin. Subsequent
  // replacement is allowed, but the retired path is no longer approved.
  pins.release(media);
  require(DeleteFileW((root/L"image.png").c_str()),"retired media must allow replacement");
  write(root/L"image.png","replacement");
  denied([&]{pins.requireFile(root/L"image.png");},"released media path retained authority");
  pins.requireFile(root/L"Texture"/L"alpha.png");
}
int main(){
  try{
    {Temp temp;test(temp.root);}
    // The real data worker receives a verbatim path for long-path support.
    {Temp temp;test(action75::nativeAbsolutePath(temp.root));}
    std::cout<<"PASS normal and verbatim data pin membership, post-scan additions, case-compatible paths, media release\n";
    return 0;
  }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
