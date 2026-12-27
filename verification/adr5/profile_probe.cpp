#include "ProfileRevision.h"
#include <iostream>

int main() {
  std::uint64_t floor, loaded, issued;
  while (std::cin >> floor >> loaded >> issued) {
    const auto result = action75::detail::invalidatedProfileFloor(
        floor ? std::optional{floor} : std::nullopt, loaded, issued);
    if (result)
      std::cout << *result << '\n';
    else
      std::cout << "none\n"; // Distinct from a wrapped zero.
  }
}
