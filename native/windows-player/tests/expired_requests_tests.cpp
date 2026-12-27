#include "ExpiredRequests.h"
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>

using action75::ExpiredRequests;
#define CHECK(expr) do { if (!(expr)) { std::cerr << __LINE__ << ": " #expr "\n"; std::exit(1); } } while (false)

int main() {
  ExpiredRequests selections, settings;
  const std::string first(32, '0');
  selections.retire(first);
  CHECK(selections.expired(first));
  CHECK(!settings.expired(first));
  // Every bit matters, including leading zeroes and the last nibble.
  for (size_t i = 0; i < first.size(); ++i) {
    auto other = first;
    for (char digit : std::string("123456789abcdef")) {
      other[i] = digit;
      CHECK(!selections.expired(other));
    }
  }
  auto id = first;
  for (unsigned i = 0; i < 262144; ++i) {
    for (unsigned j = 0; j < 5; ++j)
      id[31 - j] = "0123456789abcdef"[(i >> (4 * j)) & 15];
    selections.requireSpace();
    selections.retire(id); // The first ID is a duplicate.
  }
  try {
    selections.requireSpace();
    CHECK(false);
  } catch (const std::runtime_error &) {
  }
  CHECK(selections.expired(first));
  CHECK(selections.expired(id));
  CHECK(!selections.expired(std::string(32, 'f')));
  // A current selection can still be archived by an unticketed switch.
  selections.retire(std::string(32, 'f'));
  CHECK(selections.expired(std::string(32, 'f')));
  CHECK(selections.expired(first));
  settings.requireSpace();
  settings.retire(first);
  CHECK(settings.expired(first));
  ExpiredRequests restarted;
  CHECK(!restarted.expired(first));
  restarted.requireSpace();
  std::cout << "Exact session IDs, independent domains and capacity passed\n";
}
