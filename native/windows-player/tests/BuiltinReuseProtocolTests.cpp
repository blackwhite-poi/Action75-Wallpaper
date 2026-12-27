#include "NativeBuiltinReuse.h"
#include <cassert>
#include <iostream>
using namespace action75::worker;
int main() {
  const std::string digest(64, 'a');
  const BuiltinReuseIdentity first{{1,2}, "Atlas12.dll", digest};
  const BuiltinReuseIdentity second{{1,2}, "Atlas12.dll", digest};
  assert(sameBuiltinReuseIdentity(first, second));
  assert(!sameBuiltinReuseIdentity(first, {{2,1}, "Atlas12.dll", digest}));
  assert(!sameBuiltinReuseIdentity(first, {{1,2}, "Other.dll", digest}));
  assert(!sameBuiltinReuseIdentity(first, {{1,2}, "Atlas12.dll", std::string(64, 'b')}));
  assert(!sameBuiltinReuseIdentity(first, {{1,2}, "Atlas12.dll", ""}));
  assert(!sameBuiltinReuseIdentity({{1,2}, "Atlas12.dll", "bad"}, {{1,2}, "Atlas12.dll", "bad"}));
  for (auto variant : {"afterimage", "carrier", "folio", "tidal-glass"})
    assert(isReviewedAtlasVariant(variant));
  assert(!isReviewedAtlasVariant("paintball-native"));
  assert(!isReviewedAtlasVariant("Atlas12.dll"));
  ReuseControl r{};
  r.version = ReuseControlVersion;
  r.op = ReuseOp::Attach;
  r.sequence = 1;
  r.channels = {1,2,3,4,5,6};
  wcscpy_s(r.pack, L"C:\\private\\pack");
  wcscpy_s(r.module, L"C:\\private\\pack\\Atlas12.dll");
  strcpy_s(r.packDigest, digest.c_str());
  assert(validAttachControl(r));
  r.channels.done = r.channels.request;
  assert(!validAttachControl(r));
  r.channels.done = 6;
  r.packDigest[1] = 'z';
  assert(!validAttachControl(r));
  strcpy_s(r.packDigest, digest.c_str());
  r.version = 0;
  assert(!validAttachControl(r));
  r.version = ReuseControlVersion;
  r.channels.target = UINTPTR_MAX;
  assert(!validAttachControl(r));
  std::cout << "builtin reuse control contract passed\n";
}
