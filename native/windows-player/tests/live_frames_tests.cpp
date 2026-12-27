#include "LiveFrames.h"
#include <iostream>
#include <future>
#include <memory>
#include <stdexcept>

using namespace action75;

static void require(bool condition, const char *why) {
  if (!condition) throw std::runtime_error(why);
}

int main() try {
  LiveFrames publisher;
  auto pixels = std::make_unique<PreviewPixels>();
  const auto epoch = publisher.epoch();
  const auto name = publisher.open("demo", 9);
  const auto map = OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str());
  require(map, "no shared preview");
  auto view = static_cast<const DWORD *>(MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0));
  require(view, "reader could not map");
  pixels->rgba[0][0] = 42;
  // A successful render can still have a busy or occluded Present. Next
  // render may deliver the preceding render's pipelined readback.
  publisher.beginFrame();
  publisher.complete(DXGI_ERROR_WAS_STILL_DRAWING, 1);
  publisher.beginFrame();
  publisher.complete(S_OK, 2, pixels.get(), true);
  require(!view[0], "busy frame leaked via delayed readback");
  publisher.beginFrame();
  publisher.complete(DXGI_STATUS_OCCLUDED, 3, pixels.get());
  require(!view[0], "occluded frame appeared as live");
  publisher.beginFrame();
  publisher.complete(S_OK, 4, pixels.get());
  require(view[0] && view[1] == 42, "missing published pixel");
  auto trailer = view + 1 + sizeof(PreviewPixels) / sizeof(DWORD);
  require(trailer[0] == 2 && trailer[3] == 9 && !trailer[4] &&
      (uint64_t(trailer[1]) | (uint64_t(trailer[2]) << 32)) == epoch, "wrong lease identity");
  require(trailer[5] == 4 && !trailer[6], "wire frame number must identify the submitted frame");
  const auto sequence = view[0];
  publisher.complete(S_OK, 5, pixels.get());
  require(view[0] == sequence, "unrequested frame published");
  auto guard = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, (name + L"-guard").c_str());
  require(guard && WaitForSingleObject(guard, 0) == WAIT_OBJECT_0, "slow reader lock");
  auto producer = std::async(std::launch::async, [&] {
    for (unsigned n = 6; n <= 206; ++n) {
      pixels->rgba[0][0] = n;
      publisher.beginFrame();
      publisher.complete(S_OK, n, pixels.get());
    }
  });
  const auto state = producer.wait_for(std::chrono::seconds(2));
  ReleaseMutex(guard);
  producer.get();
  CloseHandle(guard);
  require(state == std::future_status::ready && view[0] == sequence, "producer waited on reader");
  const auto quiet = GetTickCount64() + 3000;
  require(!publisher.releaseIdleReadback(quiet), "pending reader retry released too early");
  publisher.poll();
  require(view[0] == sequence + 1 && trailer[5] == 206 && view[1] == 206, "latest static frame lost");
  require(publisher.releaseIdleReadback(quiet) && !publisher.releaseIdleReadback(quiet) &&
      publisher.matches(name) && publisher.epoch() == epoch && view[1] == 206, "idle retry cleanup lost lease or pixel");
  publisher.beginFrame();
  publisher.complete(S_OK, 207);
  publisher.beginFrame();
  publisher.complete(S_OK, 208, pixels.get(), true);
  require(trailer[5] == 207, "readback labelled with following submit");
  publisher.beginFrame();
  publisher.invalidate();
  require(!view[0] && !trailer[0], "reader retaining an expired mapping can still consume the old frame");
  require(publisher.epoch() != epoch, "generation reused");
  require(publisher.open("demo") != name, "reconnected to old mapping");
  publisher.complete(S_OK, 209, pixels.get());
  const auto next = OpenFileMappingW(FILE_MAP_READ, FALSE, publisher.open("demo").c_str());
  auto fresh = static_cast<const DWORD *>(MapViewOfFile(next, FILE_MAP_READ, 0, 0, 0));
  require(fresh && !fresh[0], "in-flight old source survived same-ID reconnect");
  publisher.beginFrame();
  publisher.complete(S_OK, 210, pixels.get(), true);
  require(!fresh[0], "delayed old readback survived reconnect");
  publisher.beginFrame();
  publisher.complete(S_OK, 211, pixels.get());
  require(fresh[0] == 1 && !view[0], "first fresh publication lost");
  UnmapViewOfFile(fresh);
  CloseHandle(next);
  UnmapViewOfFile(view);
  CloseHandle(map);
  std::cout << "Live preview lease and reconnect passed\n";
} catch (const std::exception &error) {
  std::cerr << error.what() << '\n';
  return 1;
}
