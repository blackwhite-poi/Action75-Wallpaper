#include "SceneWorker.h"

#include <iostream>
#include <stdexcept>
#include <vector>

using namespace action75;

static void require(bool ok, const char *message) {
  if (!ok)
    throw std::runtime_error(message);
}

int main() {
  try {
    SceneWorker worker;
    worker.create();
    worker.holdSettings(true);
    worker.deferInput(A75_PAUSE, 0, 0, "");
    for (int i = 0; i != 127; ++i)
      worker.deferInput(i % 2 ? A75_KEY_UP : A75_KEY_DOWN, 0, 0, "KeyA");
    const auto decision = worker.deferInput(A75_KEY_DOWN, 0, 0, "KeyB");
    require(decision == SceneWorker::InputDecision::Overflow,
            "Player must know to drop held keys and pointer capture when the queue overflows");
    worker.holdSettings(false);
    std::vector<uint32_t> events;
    const auto drain = [&] {
      // A scheduler preemption may span the four-millisecond drain budget.
      for (auto remaining = worker.queued(); remaining && worker.queued(); --remaining)
        worker.afterPresent([&](uint32_t type, float, float, const char *) {
          events.push_back(type);
          return true;
        });
      require(!worker.queued(), "Input queue did not drain");
    };
    drain();
    require(events == std::vector<uint32_t>{A75_INPUT_RESET, A75_PAUSE},
            "Overflow replayed a key after resetting the paused scene");
    events.clear();
    worker.holdSettings(true);
    worker.deferInput(A75_INPUT_RESET, 0, 0, "");
    worker.deferInput(A75_PAUSE, 0, 0, "");
    worker.deferInput(A75_RESUME, 0, 0, "");
    for (int i = 0; i != 125; ++i)
      worker.deferInput(A75_KEY_UP, 0, 0, "KeyB");
    require(worker.queued() == 128, "Diagnostic overflow must start at capacity");
    require(worker.deferInput(A75_KEY_UP, 0, 0, "KeyA") == SceneWorker::InputDecision::Overflow &&
                worker.queued() == 2, "Overflow must signal reset and retain only the latest mode");
    worker.holdSettings(false);
    drain();
    require(events == std::vector<uint32_t>{A75_INPUT_RESET, A75_RESUME},
            "An old release must not replay after overflow");
    events.clear();
    worker.holdSettings(true);
    worker.deferInput(A75_RESUME, 0, 0, "");
    worker.deferInput(A75_KEY_DOWN, 0, 0, "KeyA");
    worker.deferInput(A75_INPUT_RESET, 0, 0, "");
    worker.deferInput(A75_KEY_DOWN, 0, 0, "KeyC");
    worker.deferInput(A75_KEY_UP, 0, 0, "KeyC");
    worker.holdSettings(false);
    drain();
    require(events == std::vector<uint32_t>{A75_INPUT_RESET, A75_RESUME, A75_KEY_DOWN, A75_KEY_UP},
            "Handoff must preserve the latest mode and only the fresh key pair");
    events.clear();
    worker.holdSettings(true);
    worker.deferInput(A75_RESUME, 0, 0, "");
    for (int i = 0; i < 63; ++i) {
      worker.deferInput(A75_KEY_DOWN, 0, 0, "KeyA");
      worker.deferInput(A75_KEY_UP, 0, 0, "KeyA");
    }
    require(worker.queued() == 127 &&
                worker.deferInput(A75_POINTER_DOWN, .5f, .5f, "") == SceneWorker::InputDecision::Queued &&
                worker.queued() == 128, "Pointer press must fit in the last slot");
    require(worker.deferInput(A75_POINTER_UP, .5f, .5f, "") == SceneWorker::InputDecision::Overflow,
            "A dropped pointer release must signal capture cancellation to the host");
    worker.deferInput(A75_POINTER_DOWN, .3f, .3f, "");
    worker.deferInput(A75_POINTER_MOVE, .4f, .4f, "");
    worker.deferInput(A75_POINTER_MOVE, .5f, .5f, "");
    worker.deferInput(A75_POINTER_UP, .5f, .5f, "");
    worker.holdSettings(false);
    drain();
    require(events == std::vector<uint32_t>{A75_INPUT_RESET, A75_RESUME, A75_POINTER_DOWN,
                                             A75_POINTER_MOVE, A75_POINTER_UP},
            "Overflow must isolate the next drag and coalesce only its consecutive moves");
    std::cout << "PASS: input overflow and source reset discard old gestures and preserve mode\n";
    return 0;
  } catch (const std::exception &e) {
    std::cerr << "FAIL: " << e.what() << '\n';
    return 1;
  }
}
