#include "PresentationSlot.h"
#include <iostream>
#include <stdexcept>
#include <string>

using Slot = action75::PresentationSlot;
using Reply = Slot::Reply;
using Attempt = Slot::Attempt;

// Echo payloads which Lean attaches to a successful reply. For request and
// begin the payload comes only from the production API, never from the fixture.
static void write(Attempt a) {
  std::cout << ' ' << a.frame.ticket << ' ' << a.frame.epoch << ' ' << a.serial;
}

static void step(Slot &slot, const std::string &op, Attempt a, const std::string &outcome) {
  const auto ticket = a.frame.ticket;
  Reply reply;
  if (op == "request") {
    const auto f = slot.request();
    std::cout << "issued " << f.ticket << ' ' << f.epoch;
    return;
  } else if (op == "begin") {
    if (const auto sent = slot.begin(a.frame)) {
      std::cout << "send";
      write(*sent);
      return;
    }
    reply = Reply::Ignored;
  } else if (op == "cancel") {
    reply = slot.cancel(ticket);
  } else if (op == "invalidate") {
    reply = slot.invalidate();
  } else if (op == "timeout") {
    reply = slot.timeout(a);
  } else if (op == "complete") {
    reply = slot.complete(a, outcome == "accepted" ? Slot::Outcome::Accepted :
                             outcome == "busy" ? Slot::Outcome::Busy : Slot::Outcome::Failed);
  } else {
    throw std::runtime_error("unknown event");
  }
  switch (reply) {
  case Reply::Cancelled: std::cout << "cancelled " << ticket; break;
  case Reply::Ignored: std::cout << "ignored"; break;
  case Reply::Settling: std::cout << "settling"; break;
  case Reply::Invalidated: std::cout << "invalidated"; break;
  case Reply::Unknown: std::cout << "unknown"; break;
  case Reply::Retryable: std::cout << "retryable"; break;
  case Reply::Settled:
    std::cout << "settled";
    write(a);
    std::cout << ' ' << outcome;
    break;
  default: throw std::runtime_error("unexpected reply");
  }
}

static void snapshot(const Slot &slot) {
  const auto s = slot.snapshot();
  if (slot.occupied() != s.slot.has_value() || slot.epoch() != s.epoch || slot.uncertain() != s.uncertain)
    throw std::runtime_error("inconsistent observations");
  std::cout << " | " << s.latest << ' ' << s.epoch << ' ' << s.serial << ' '
            << s.pending << ' ' << s.uncertain << ' ' << s.stopRetry;
  for (const auto &held : {s.slot, s.last}) {
    if (held)
      write(*held);
    else
      std::cout << " -";
  }
  std::cout << '\n';
}

// Depth-first traversal in the same event order as slot_paths.lean.
// Every branch starts with a copy of a publicly reached state.
static void enumerate(const Slot &start, unsigned depth) {
  if (!depth)
    return;
  const auto s = start.snapshot();
  const Attempt latest{{s.latest, s.epoch}, 0};
  const Attempt owner = s.slot.value_or(latest);
  const auto visit = [&](const char *op, Attempt a, const char *result = "-") {
    auto slot = start;
    step(slot, op, a, result);
    snapshot(slot);
    enumerate(slot, depth - 1);
  };
  visit("request", latest);
  visit("invalidate", latest);
  visit("begin", latest);
  visit("cancel", latest);
  visit("cancel", owner);
  visit("timeout", owner);
  visit("complete", owner, "accepted");
  visit("complete", owner, "busy");
  visit("complete", owner, "failed");
}

int main(int argc, char **argv) {
  std::ios::sync_with_stdio(false);
  std::cin.tie(nullptr);
  if (argc == 2 && std::string(argv[1]) == "--enumerate") {
    enumerate(Slot{}, 6);
    return 0;
  }
  Slot slot;
  std::string op, outcome;
  Attempt a{};
  unsigned index;
  while (std::cin >> index >> op >> a.frame.ticket >> a.frame.epoch >> a.serial >> outcome) {
    if (!index)
      slot = Slot{};
    step(slot, op, a, outcome);
    snapshot(slot);
  }
}
