#include "NativeBuiltinEndpoint.h"
#include <cassert>
#include <iostream>
#include <thread>
using namespace action75::worker;
int main() {
  Handle process(OpenProcess(SYNCHRONIZE | PROCESS_DUP_HANDLE, FALSE, GetCurrentProcessId()));
  assert(process.value);
  const std::string digest(64, 'a');
  const std::filesystem::path pack = L"C:\\private\\pack";
  const auto module = pack / L"Atlas12.dll";
  Handle mapping(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Mailbox), nullptr));
  Handle request(CreateEventW(nullptr, FALSE, FALSE, nullptr));
  Handle reply(CreateEventW(nullptr, FALSE, FALSE, nullptr));
  Handle target(CreateEventW(nullptr, FALSE, FALSE, nullptr));
  Handle done(CreateEventW(nullptr, TRUE, FALSE, nullptr));
  const std::array<HANDLE, 6> channels{mapping.value, request.value, reply.value, target.value, nullptr, done.value};
  assert(mapping.value && request.value && reply.value && target.value && done.value);
  for (bool loseReply : {false, true}) {
    BuiltinReuseEndpoint endpoint;
    assert(endpoint.initialize());
    const auto inherited = endpoint.inherited();
    auto *control = static_cast<ReuseControl *>(MapViewOfFile(inherited[0], FILE_MAP_ALL_ACCESS, 0, 0,
                                                              sizeof(ReuseControl)));
    assert(control);
    auto invalid = endpoint.attach(process.value, channels, pack, module, "bad", {1, 2}, 20);
    assert(invalid == E_INVALIDARG);
    assert(WaitForSingleObject(inherited[1], 0) == WAIT_TIMEOUT);
    // CPU-only transport contract: actual duplicate handles and Win32 events;
    // no claim about runtime authorization or renderer output is made here.
    auto recipient = std::thread([&] {
      assert(WaitForSingleObject(inherited[1], 2000) == WAIT_OBJECT_0);
      assert(validAttachControl(*control));
      assert(control->sequence == 1);
      assert(control->adapter.LowPart == 1 && control->adapter.HighPart == 2);
      assert(std::wstring_view(control->pack) == pack.native());
      assert(std::wstring_view(control->module) == module.native());
      assert(std::string_view(control->packDigest) == digest);
      const auto c = control->channels;
      assert(reinterpret_cast<HANDLE>(c.mapping) != mapping.value);
      auto *scene = MapViewOfFile(reinterpret_cast<HANDLE>(c.mapping), FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Mailbox));
      assert(scene);
      UnmapViewOfFile(scene);
      for (const auto value : {c.mapping, c.request, c.response, c.target, c.done})
        assert(CloseHandle(reinterpret_cast<HANDLE>(value)));
      if (loseReply) return;
      control->status = S_OK;
      assert(SetEvent(inherited[2]));
      assert(WaitForSingleObject(inherited[1], 2000) == WAIT_OBJECT_0);
      assert(control->op == ReuseOp::Shutdown && control->sequence == 2);
      control->status = S_OK;
      assert(SetEvent(inherited[2]));
    });
    HRESULT result = endpoint.attach(process.value, channels, pack, module, digest, {1,2},
                                      loseReply ? 50 : 2000);
    if (loseReply) {
      assert(result == HRESULT_FROM_WIN32(WAIT_TIMEOUT));
      assert(!endpoint.healthy());
      assert(endpoint.attach(process.value, channels, pack, module, digest, {1,2}, 20) == E_HANDLE);
    } else {
      if (result != S_OK) std::cerr << "unexpected result 0x" << std::hex << static_cast<unsigned long>(result) << " last " << GetLastError() << std::endl;
      assert(result == S_OK);
      assert(endpoint.healthy());
      assert(endpoint.shutdown(process.value, 2000) == S_OK);
    }
    recipient.join();
    UnmapViewOfFile(control);
  }
  std::cout << "builtin private channel handle transfer and timeout passed\n";
}
