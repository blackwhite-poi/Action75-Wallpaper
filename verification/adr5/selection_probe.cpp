#include "SelectionCommit.h"
#include <iostream>
#include <string>

static_assert(action75::detail::nextSelection(0) == 1);
static_assert(action75::detail::nextSelection(UINT64_MAX - 1) == UINT64_MAX);
static_assert(action75::detail::nextSelection(UINT64_MAX) == 0);

// Each line starts a new session. Every prefix is sent separately, so
// intermediate results and stale receipts are checked as well as the final one.
int main() {
  std::ios::sync_with_stdio(false);
  std::cin.tie(nullptr);
  std::string word;
  while (std::cin >> word) {
    action75::SelectionCommit selection;
    std::uint64_t reply = 0;
    for (const char op : word) {
      const auto id = selection.latest();
      const auto prior = id ? id - 1 : 0;
      reply = 0;
      switch (op) {
      case 'B': reply = selection.begin(); break;
      case 'A': reply = selection.accept(id); break;
      case 'R': selection.reject(id); break;
      case 'a': reply = selection.accept(prior); break;
      case 'r': selection.reject(prior); break;
      case 'C': selection.clear(); break;
      case 'Z': reply = selection.accept(0); break;
      case 'F': reply = selection.accept(id + 1); break;
      case '.': break;
      default: return 1;
      }
    }
    if (selection.latest() > word.size())
      return 2;
    for (std::uint64_t n = 0; n <= selection.latest() + 1; ++n)
      if (selection.current(n) != (n != 0 && n == selection.active()))
        return 3;
    std::cout << word << ' ' << selection.latest() << ' ' << selection.active() << ' ' << reply << '\n';
  }
}
