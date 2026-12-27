// Exercise the real frame and queue interfaces. Link this probe alone: only
// the external worker mailbox has scripted replies (NativePluginSession.cpp
// 1716-1728: a render or an event occupies the mailbox until it is drained).
#include "FrameCommit.h"
#include "SceneWorker.h"
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {
struct Mailbox {
  bool drawing = false;
  uint32_t event = 0;
  bool ready = false;
} box;
}

namespace action75 {
struct NativePluginSession::Impl {};
NativePluginSession::NativePluginSession() = default;
NativePluginSession::~NativePluginSession() = default;
bool NativePluginSession::renderPending() const noexcept { return box.drawing; }
bool NativePluginSession::eventPending() const noexcept { return box.event != 0; }
bool NativePluginSession::mailboxPending() const noexcept { return box.drawing || box.event; }
bool NativePluginSession::hitTestPending() const noexcept { return false; }
bool NativePluginSession::pollHitTest(std::string &) { throw std::logic_error("unexpected hit test"); }
bool NativePluginSession::pollEvent(uint32_t &type, std::string &) {
  if (!box.event)
    throw std::logic_error("event polled twice");
  if (box.ready)
    type = std::exchange(box.event, 0u);
  return true;
}
} // namespace action75

using action75::FrameCommit;
using action75::SceneWorker;
using Tick = SceneWorker::Tick;

static void require(bool ok, const char *why) {
  if (!ok)
    throw std::logic_error(why);
}

// One in-flight draw. W = wake, T = toggle pause, R = input reset,
// K = key, P = poll before the old reply is ready.
static void exercise(const std::string &trace) {
  SceneWorker worker;
  worker.create();
  FrameCommit frame;
  frame.begin();
  box = {true, 0, false};
  bool paused = false, revoked = false, due = false;
  std::vector<uint32_t> sent, completed;
  std::string error;
  auto deliver = [&](uint32_t type, float, float, const char *) {
    require(!box.drawing && !box.event, "callback overtook an outstanding reply");
    sent.push_back(type);
    box.event = type;
    box.ready = false;
    return true;
  };
  auto tick = [&] {
    return worker.beforeDraw(error, frame.canSubmit(), [&] {
      require(revoked && box.drawing, "discarded a current or absent frame");
      if (box.ready)
        box.drawing = false;
      return true;
    }, deliver, [&](uint32_t type) {
      completed.push_back(type);
      return true;
    });
  };
  for (char op : trace) {
    uint32_t input = 0;
    switch (op) {
    case 'W':
      frame.request();
      due = true;
      break;
    case 'T':
      paused = !paused;
      require(worker.setSuspended(paused), "lost mode transition");
      if (paused) frame.revoke(); else frame.invalidate();
      revoked = true;
      due = !paused;
      input = paused ? A75_PAUSE : A75_RESUME;
      break;
    case 'R':
      frame.invalidate();
      revoked = due = true;
      input = A75_INPUT_RESET;
      break;
    case 'K':
      input = A75_KEY_DOWN;
      break;
    case 'P':
      require(tick() == (revoked ? Tick::CallbacksOnly : Tick::ContinueFrame),
              "wrong tick while old frame is pending");
      break;
    }
    if (input)
      require(worker.deferInput(input, 0, 0, "KeyA") == SceneWorker::InputDecision::Queued,
              "input bypassed the outstanding frame");
    require(frame.canSubmit() == !revoked && frame.needed() == (!revoked || due),
            "wrong permission or redraw during draw");
  }

  box.ready = true;
  if (revoked) {
    require(tick() == Tick::CallbacksOnly && !box.drawing, "old frame not drained before restart");
    require(!frame.complete(FrameCommit::Result::Accepted), "stale reply accepted");
  } else {
    require(tick() == Tick::ContinueFrame, "current frame lost");
    box.drawing = false;
    require(frame.complete(FrameCommit::Result::Accepted), "current reply rejected");
    worker.afterPresent(deliver);
  }
  // The last reset cuts the input history, except for the then-current mode.
  std::vector<uint32_t> expected;
  const auto reset = trace.rfind('R');
  bool mode = false;
  for (size_t i = 0; i < trace.size(); ++i) {
    if (trace[i] == 'T') mode = !mode;
    if (i == reset) {
      expected.push_back(A75_INPUT_RESET);
      if (trace.find('T') < i) expected.push_back(mode ? A75_PAUSE : A75_RESUME);
    } else if (reset == std::string::npos || i > reset) {
      if (trace[i] == 'T') expected.push_back(mode ? A75_PAUSE : A75_RESUME);
      if (trace[i] == 'K') expected.push_back(A75_KEY_DOWN);
    }
  }
  for (size_t i = 0; i < expected.size(); ++i) {
    require(box.event == expected[i] && tick() == Tick::CallbacksOnly && completed.size() == i,
            "pending callback overtaken or reordered");
    box.ready = true;
    require(tick() == Tick::CallbacksOnly && completed.size() == i + 1, "callback not settled");
  }
  require(sent == expected && completed == expected && !worker.pending(), "wrong callback history");
  require(!frame.canSubmit() && frame.needed() == due, "lost or invented redraw");
  require(tick() == Tick::StartFrame, "next draw still blocked");
  if (due) {
    frame.begin();
    require(frame.complete(FrameCommit::Result::Accepted) && !frame.needed(), "fresh draw failed");
  }
}

static unsigned enumerate(const std::string &trace) {
  try {
    exercise(trace);
  } catch (const std::exception &ex) {
    std::cerr << "begin " << trace << " drain: " << ex.what() << '\n';
    throw;
  }
  unsigned count = 1;
  if (trace.size() < 5)
    for (char op : std::string("WTRKP"))
      count += enumerate(trace + op);
  return count;
}

int main() {
  try {
    const auto count = enumerate("");
    std::cout << count << " FrameCommit + SceneWorker schedules passed (scripted mailbox)\n";
    return 0;
  } catch (const std::exception &) {
    return 1;
  }
}
