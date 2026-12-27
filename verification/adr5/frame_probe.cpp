// Compare public observations only. This program never creates a player or a GPU.
#include "FrameCommit.h"
#include <iostream>
#include <string>

using action75::FrameCommit;
using Result = FrameCommit::Result;

int main() {
  std::string phase, event;
  while (std::cin >> phase >> event) {
    FrameCommit f;
    if (!f.needed() || f.canSubmit())
      return 1;
    if (phase == "idle")
      f.revoke();
    else if (phase == "drawing")
      f.begin();
    else if (phase == "changed") {
      f.begin();
      f.request();
    } else if (phase != "due")
      return 2;

    bool accepted = false;
    if (event == "request")
      f.request();
    else if (event == "invalidate")
      f.invalidate();
    else if (event == "revoke")
      f.revoke();
    else if (event == "begin")
      f.begin();
    else if (event == "accepted")
      accepted = f.complete(Result::Accepted);
    else if (event == "busy")
      accepted = f.complete(Result::Busy);
    else if (event == "occluded")
      accepted = f.complete(Result::Occluded);
    else if (event == "failed")
      accepted = f.complete(Result::Failed);
    else
      return 3;

    // A final accepted completion exposes the latent redraw in "changed".
    std::cout << phase << ' ' << event << ' ' << accepted << ' '
              << f.canSubmit() << ' ' << f.needed() << ' ';
    f.complete(Result::Accepted);
    std::cout << f.needed() << '\n';
  }
  return 0;
}
