#include "PreviewPipeWriter.h"
#include <iostream>
#include <memory>
#include <stdexcept>

using namespace action75;
using namespace std::chrono_literals;
static constexpr DWORD Bytes = 8 + 768 * 288 * 4;
static void require(bool ok,const char* msg){if(!ok) throw std::runtime_error(msg);}
struct Pipe {
 HANDLE read=nullptr,write=nullptr;
 Pipe(){require(CreatePipe(&read,&write,nullptr,4096)!=FALSE,"CreatePipe");}
 ~Pipe(){if(read)CloseHandle(read);if(write)CloseHandle(write);}
};
static void blocked(PreviewPipeWriter& p) {
 // When suspend fails the writer has swapped in a frame (and promptly
 // blocks on an anonymous 4 KiB pipe, because the reader has read nothing).
 const auto deadline=std::chrono::steady_clock::now()+5s;
 while(std::chrono::steady_clock::now()<deadline) {
  if(!p.suspendSource(1ms)) return;
  p.resumeSource(false);
  std::this_thread::sleep_for(1ms);
 }
 throw std::runtime_error("Writer never started");
}
static std::vector<uint8_t> readFrame(HANDLE pipe) {
 std::vector<uint8_t> data(Bytes);
 DWORD offset=0;
 while(offset<Bytes) {
  DWORD read=0;
  require(ReadFile(pipe,data.data()+offset,Bytes-offset,&read,nullptr)!=FALSE && read>0,"ReadFrame");
  offset+=read;
 }
 return data;
}
int main(){
 try {
  {
   // Red control: the old strategy writes an entire RGBA frame directly
   // on the calling render thread. In an actual unread anonymous pipe that
   // synchronous WriteFile cannot return. This is Win32 behavior, not a mock.
   Pipe pipe;
   std::atomic<bool> entered{false},returned{false};
   std::thread old([&]{
     std::vector<uint8_t> data(Bytes,12);
     DWORD n=0;entered=true;
     WriteFile(pipe.write,data.data(),Bytes,&n,nullptr);
     returned=true;
   });
   while(!entered)std::this_thread::sleep_for(1ms);
   std::this_thread::sleep_for(200ms);
   require(!returned,"Old synchronous write unexpectedly returned on unread pipe");
   while(WaitForSingleObject(old.native_handle(),10)==WAIT_TIMEOUT)
     CancelSynchronousIo(old.native_handle());
   old.join();
  }
  {
   Pipe pipe;
   auto writer=std::make_unique<PreviewPipeWriter>(pipe.write,Bytes);
   auto submit=[&](uint8_t v){require(writer->submit([&](auto* out){std::fill(out,out+Bytes,v);}),"submit");};
   submit(1);blocked(*writer);
   // An old frame already occupies part of this byte stream. A successful
   // pause or hide must not let it finish after the control acknowledgement.
   const auto barrier = std::chrono::steady_clock::now();
   require(!writer->fenceCommand("pause"),"pause acknowledged an unread partial frame");
   require(!writer->fenceCommand("hide"),"hide acknowledged an unread partial frame");
   require(writer->fenceCommand("status"),"ordinary status blocked by reader");
   require(std::chrono::steady_clock::now()-barrier<1s,"preview command stalled");
   const auto begin=std::chrono::steady_clock::now();
   for(int i=2;i<=200;++i)submit(uint8_t(i));
   require(std::chrono::steady_clock::now()-begin<2s,"Producer blocked by reader");
   auto first=readFrame(pipe.read), latest=readFrame(pipe.read);
   require(first.front()==1 && first.back()==1 && latest.front()==200 && latest.back()==200,"order/latest corrupted");
   require(writer->fenceCommand("pause"), "pause failed after draining");
   submit(77);
   writer->resumeSource(true);
   submit(78);
   require(readFrame(pipe.read)[0]==78, "old unsent frame survived confirmed pause");
   const auto stop=std::chrono::steady_clock::now();
   // Block once more then destroy with reader still open and never consuming.
   submit(201);blocked(*writer);writer.reset();
   require(std::chrono::steady_clock::now()-stop<2s,"Blocked WriteFile was not canceled");
  }
  {
   Pipe pipe;
   auto writer=std::make_unique<PreviewPipeWriter>(pipe.write,Bytes);
   auto submit=[&](uint8_t v){require(writer->submit([&](auto* out){std::fill(out,out+Bytes,v);}),"submit");};
   submit(30);blocked(*writer);
   std::atomic<bool> done{false},ok{false};
   std::thread ipc([&]{ok=writer->suspendSource(2s);done=true;});
   std::this_thread::sleep_for(50ms);
   require(!done,"Source ACK preceded partial old frame");
   submit(31); // old-source render is still active and can replace pending
   require(readFrame(pipe.read)[0]==30,"Old in-flight frame corrupted");
   ipc.join();
   require(ok,"Consuming reader should permit legacy source selection");
   writer->resumeSource(true);
   submit(32);
   require(readFrame(pipe.read)[0]==32,"Unsent old source survived commit");
  }
  {
   Pipe pipe;
   auto writer=std::make_unique<PreviewPipeWriter>(pipe.write,Bytes);
   require(writer->submit([](auto* p){std::fill(p,p+Bytes,99);}),"submit drain failure fixture");
   blocked(*writer);
   std::atomic<bool> done{false},ok{true};
   std::thread ipc([&]{ok=writer->suspendSource(2s);done=true;});
   std::this_thread::sleep_for(50ms);
   require(!done,"Was not waiting for partial frame");
   CloseHandle(pipe.read);pipe.read=nullptr;
   ipc.join();
   require(!ok,"A failed pipe write acknowledged the source drain");
  }
  {
   Pipe pipe;
   auto writer=std::make_unique<PreviewPipeWriter>(pipe.write,Bytes);
   // Idle disconnect detected by writer probe instead of renderer's blocking call.
   CloseHandle(pipe.read);pipe.read=nullptr;
   const auto until=std::chrono::steady_clock::now()+3s;
   while(writer->connected()&&std::chrono::steady_clock::now()<until)std::this_thread::sleep_for(5ms);
   require(!writer->connected(),"Idle closed reader not detected");
  }
  std::cout<<"Actual Win32 anonymous pipe: slow reader, newest pending frame, cancellation, idle disconnect passed\n";
  return 0;
 } catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 1;}
}
