#include "FrameCommit.h"
#include "StaticMediaPresentation.h"
#include <cstdlib>
#include <iostream>

using action75::FrameCommit;
using Result = FrameCommit::Result;
#define CHECK(expr) do { if (!(expr)) { std::cerr << __LINE__ << ": " #expr "\n"; std::exit(1); } } while (false)

int main() {
  action75::StaticMediaPresentation still;
  CHECK(still.due(0));
  CHECK(still.complete(Result::Occluded, 10) == 250);
  CHECK(!still.due(259) && still.due(260));
  CHECK(still.complete(Result::Busy, 260) == 33);
  CHECK(!still.due(292) && still.due(293));
  still.hide(); // Cancel the wait. A successful show can use the existing texture.
  CHECK(still.due(261));
  CHECK(!still.complete(Result::Accepted, 261));
  still.hide();
  CHECK(!still.due(10000)); // A stale timer cannot resubmit an accepted still.
  still = {};
  CHECK(still.due(10000));
  CHECK(!still.complete(Result::Failed, 10000));
  CHECK(!still.due(20000));

  action75::SceneClock clock;
  CHECK(clock.at(5) == 5);
  clock.suspend(true, 6);
  clock.suspend(true, 7);
  CHECK(clock.at(420) == 6);
  clock.suspend(false, 500);
  CHECK(clock.at(501) == 7);
  clock.suspend(true, 503);
  CHECK(clock.at(560) == 9);
  clock.suspend(false, 580);
  CHECK(clock.at(581) == 10);
  FrameCommit frame;
  CHECK(frame.needed());
  frame.begin();
  CHECK(frame.needed());
  frame.request();
  CHECK(frame.canSubmit());
  CHECK(frame.complete(Result::Accepted));
  CHECK(frame.needed()); // A fresh observer arrived while we were drawing.
  CHECK(!frame.complete(Result::Accepted));
  frame.begin();
  CHECK(!frame.complete(Result::Busy));
  CHECK(frame.needed());
  frame.begin();
  CHECK(!frame.complete(Result::Occluded));
  CHECK(frame.needed());
  frame.begin();
  frame.revoke(); // A pause overtakes the previous render.
  CHECK(!frame.canSubmit());
  CHECK(!frame.complete(Result::Accepted));
  CHECK(!frame.needed());
  frame.invalidate(); // An explicit edit is allowed once while paused.
  frame.begin();
  CHECK(frame.complete(Result::Accepted));
  CHECK(!frame.needed());

  // Exhaust every short ordering during one in-flight render. The latest
  // invalidation or pause wins. A wakeup alone cannot revive a revoked frame.
  for (unsigned n = 0; n < 4096; ++n) {
    FrameCommit f;
    f.begin();
    bool revoked = false, demand = false;
    for (unsigned i = 0; i < 6; ++i) {
      switch ((n >> (i * 2)) & 3) {
      case 0: break;
      case 1: f.request(); demand = true; break;
      case 2: f.invalidate(); revoked = demand = true; break;
      case 3: f.revoke(); revoked = true; demand = false; break;
      }
    }
    CHECK(f.canSubmit() == !revoked);
    for (auto result : {Result::Accepted, Result::Busy, Result::Occluded, Result::Failed}) {
      auto attempt = f;
      const bool accepted = !revoked && result == Result::Accepted;
      CHECK(attempt.complete(result) == accepted);
      CHECK(attempt.needed() == (demand || (!revoked && !accepted)));
      CHECK(!attempt.canSubmit());
    }
  }
  std::cout << "16384 frame completion schedules passed\n";
}
