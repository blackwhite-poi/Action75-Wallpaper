#include "LatestPreviewFrame.h"
#include <atomic>
#include <cassert>
#include <iostream>
#include <thread>
#include <condition_variable>
#include <climits>
#include <stdexcept>

using namespace action75;
using namespace std::chrono_literals;
constexpr std::size_t Bytes = 8 + 768 * 288 * 4;
void require(bool x, const char* msg) { if (!x) throw std::runtime_error(msg); }

int main() {
 // Wire contract including non-opaque alpha, padded rows, and LE dimensions.
 const std::vector<uint8_t> pixels{1,2,3,4, 11,12,13,14, 0xff,0xff,0xff,0xff,
                                   21,22,23,24, 31,32,33,34, 0xff,0xff,0xff,0xff};
 const std::vector<uint8_t> expected{2,0,0,0,2,0,0,0,1,2,3,4,11,12,13,14,21,22,23,24,31,32,33,34};
 std::vector<uint8_t> wire(expected.size());
 encodePreviewWire(wire.data(),pixels.data(),2,2,12);
 require(wire==expected,"Padded rows or premultiplied alpha changed");
 encodePreviewWire(wire.data(),expected.data()+8,2,2,8);
 require(wire==expected,"Contiguous rows changed");
 // Reader holds the first frame indefinitely. Render producer must not wait
 // on it; all subsequent frames overwrite only the pending slot.
 LatestPreviewFrame q(Bytes);
 std::atomic<bool> first{false}, release{false}, complete{false};
 std::atomic<unsigned> firstByte{0}, secondByte{0};
 auto send = [&](uint8_t value) {
   return q.submit([&](auto* p) { std::fill(p,p+Bytes,value); });
 };
 std::thread consumer([&] {
   std::vector<uint8_t> writing(Bytes);
   require(q.next(writing,5s)==LatestPreviewFrame::Next::Frame,"missing first");
   firstByte=writing.front();
   first=true;
   while(!release) std::this_thread::sleep_for(1ms);
   require(writing.front()==1 && writing.back()==1,"in-flight overwritten");
   q.sent();
   require(q.next(writing,5s)==LatestPreviewFrame::Next::Frame,"missing latest");
   secondByte=writing.front();
   require(writing.front()==200 && writing.back()==200,"pending not latest");
   q.sent();
   complete=true;
 });
 require(send(1),"enqueue first");
 auto start=std::chrono::steady_clock::now();
 while(!first && std::chrono::steady_clock::now()-start < 5s) std::this_thread::sleep_for(1ms);
 require(first,"reader did not receive");
 require(!q.suspendFor(2ms),"switch with partially sent old frame must fail");
 auto elapsed=std::chrono::steady_clock::now();
 for(int i=2;i<=200;++i) require(send(uint8_t(i)),"enqueue under pressure");
 require(std::chrono::steady_clock::now()-elapsed<2s,"producer blocked with slow reader");
 require(!complete,"negative control: reader still blocked");
 release=true;
 consumer.join();
 require(firstByte==1 && secondByte==200 && complete,"ordered latest frame");
 // A legacy source request must wait for a partial old frame off render
 // thread and succeed when the writer drains, not reject a valid switch.
 require(send(20),"queue another frame");
 std::vector<uint8_t> inFlight(Bytes);
 require(q.next(inFlight,2ms)==LatestPreviewFrame::Next::Frame,"missing old");
 std::atomic<bool> fenceSucceeded{false}, fenceReturned{false};
 std::thread fence([&]{fenceSucceeded=q.suspendFor(2s);fenceReturned=true;});
 std::this_thread::sleep_for(20ms);
 require(!fenceReturned,"source ack must wait until old write finishes");
 require(send(21),"producer must not block during source drain");
 q.sent();
 fence.join();
 require(fenceSucceeded,"valid source switch was rejected");
 q.resume(true);
 require(q.next(inFlight,2ms)==LatestPreviewFrame::Next::Probe,"old pending survived switch");
 // Pending (not yet in flight) from old source must be discarded on success,
 // preserved when selection fails. No size change permitted after construction.
 std::vector<uint8_t> writer(Bytes);
 require(send(33),"queued old");
 require(q.suspendFor(2ms),"idle switch");
 require(send(44),"renderer remains responsive during selection drain");
 q.resume(true);
 require(q.next(writer,2ms)==LatestPreviewFrame::Next::Probe,"stale old source");
 require(send(55),"queued current");
 require(q.suspendFor(2ms),"idle retry");
 q.resume(false);
 require(q.next(writer,2ms)==LatestPreviewFrame::Next::Frame && writer[0]==55,"failed selection lost pending");
 q.sent();
 require(send(56),"queue old-settings frame");
 q.discardPending();
 require(q.next(writer,2ms)==LatestPreviewFrame::Next::Probe,"old settings still pending after commit");
 require(send(57),"queue new-settings frame");
 require(q.next(writer,2ms)==LatestPreviewFrame::Next::Frame && writer[0]==57,"new settings frame missing");
 q.sent();
 require(send(88), "queue stopping fixture");
 require(q.next(writer,2ms)==LatestPreviewFrame::Next::Frame,"missing stopping fixture");
 std::atomic<bool> stoppedFence{true}, stoppedReturned{false};
 std::thread stopFence([&]{stoppedFence=q.suspendFor(5s);stoppedReturned=true;});
 std::this_thread::sleep_for(20ms);
 require(!stoppedReturned,"stop fixture didn't wait");
 q.stop();
 stopFence.join();
 require(!stoppedFence,"shutdown must abort source drain");
 require(q.next(writer,2ms)==LatestPreviewFrame::Next::Stop,"queue did not wake on stop");
 require(!send(66),"stop accepted frame");
 std::cout << "Slow-reader bounded two-frame queue, no overwrite, source switch, rollback, shutdown passed\n";
}
