#include "NativeSceneLoop.h"
#include "DeviceRemoval.h"
#include <dxgi.h>
#include <cassert>
#include <iostream>
#include <thread>
#include <memory>
using namespace action75::worker;
static_assert(previewTrimDelay(-1, 1) == 2000);
static_assert(previewTrimDelay(3000, 1) == 5000);
static_assert(previewTrimDelay(INT32_MAX, 1) == static_cast<DWORD>(INT32_MAX) + 2000u);
static_assert(previewTrimDelay(0, 1) == INFINITE);
static_assert(previewTrimDelay(16, 2) == INFINITE);
static_assert(previewTrimDelay(16, 0) == INFINITE);
static_assert(previewTrimDelay(-2, 1) == INFINITE);
struct TestTarget {
  HANDLE removed = nullptr;
  HRESULT reason = S_OK;
  HANDLE trimmed = nullptr;
  HANDLE removalEvent() const { return removed; }
  HRESULT finish(Mailbox *) { return S_OK; }
  void releaseIdlePreview() { if (trimmed) SetEvent(trimmed); }
  HRESULT removalReason() const { return reason; }
};
struct TestInstance {
  TestTarget *target12 = nullptr;
  void *state = nullptr;
  Mailbox *eventMailbox = nullptr;
  unsigned width = 100, height = 100;
  int value = 0;
  void (*onEvent)(void *, const A75Event *) = [](void *s, const A75Event *e) {
    static_cast<TestInstance *>(s)->value += e->type == A75_KEY_DOWN ? 1 : 0;
  };
  bool (*hitTest)(void *, float, float, unsigned, unsigned) = nullptr;
  void sampleBuiltinMemory(Mailbox &) {}
  HRESULT render(Mailbox &msg) { msg.delay = value; return S_OK; }
};
struct Channel {
  static Mailbox *zeroMailbox() { auto *m = new Mailbox; memset(m, 0, sizeof(*m)); return m; }
  std::unique_ptr<Mailbox> storage{zeroMailbox()};
  Mailbox &msg = *storage;
  Handle request{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
  Handle response{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
  Handle done{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
  TestInstance instance;
  std::thread thread;
  explicit Channel(int initial, TestTarget *target = nullptr) : thread([&, initial, target] {
    instance.target12 = target;
    const auto code = runSceneLoop(instance, msg, request.value, response.value,
      [initial](TestInstance &i) { i.value = initial; i.state = &i; return S_OK; }, false);
    msg.sceneExitCode = code;
    SetEvent(done.value);
  }) {}
  HRESULT call(Operation op) {
    msg.operation = op;
    msg.status = E_PENDING;
    assert(SetEvent(request.value));
    assert(WaitForSingleObject(response.value, 1000) == WAIT_OBJECT_0);
    return msg.status;
  }
  void exit() {
    msg.operation = Operation::Exit;
    assert(SetEvent(request.value));
    assert(WaitForSingleObject(done.value, 1000) == WAIT_OBJECT_0);
  }
  ~Channel() { if(thread.joinable()) thread.join(); }
};
int main() {
  const auto legacy = action75::DeviceRemoval::worker(LUID{3, 8}, 1);
  assert(legacy.diagnostic() == "device_source=worker-dx12 adapter_luid=8:3 worker_removed_reason=unknown");
  assert(!action75::DeviceRemoval::host(action75::DeviceRemoval::Source::Host11, 42, S_OK));
  // Distinct device removals must survive the cross-process mailbox.
  for (HRESULT reason : {DXGI_ERROR_DEVICE_HUNG, DXGI_ERROR_DEVICE_RESET, DXGI_ERROR_DEVICE_REMOVED}) {
    Handle removed{CreateEventW(nullptr, TRUE, TRUE, nullptr)};
    Handle request{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    Handle response{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    TestTarget target{removed.value, reason};
    TestInstance instance;
    instance.target12 = &target;
    std::unique_ptr<Mailbox> msg{Channel::zeroMailbox()};
    const auto code = runSceneLoop(instance, *msg, request.value, response.value,
      [](TestInstance &) { return E_UNEXPECTED; }, false);
    if (code != 5 || msg->compositionDeviceRemoved != reason) {
      std::cerr << "lost worker removal reason: expected " << reason
                << " got " << msg->compositionDeviceRemoved << '\n';
      return 1;
    }
  }
  // Independent scene states: prepare the candidate while the current scene
  // accepts input, then retire candidate without interrupting current playback.
  auto activeOwner = std::make_unique<Channel>(10);
  auto candidateOwner = std::make_unique<Channel>(50);
  auto &active = *activeOwner;
  auto &candidate = *candidateOwner;
  assert(active.call(Operation::Initialize) == S_OK);
  assert(candidate.call(Operation::Initialize) == S_OK);
  active.msg.type = A75_KEY_DOWN;
  assert(active.call(Operation::Event) == S_OK);
  assert(active.call(Operation::Render) == S_OK && active.msg.delay == 11);
  assert(candidate.call(Operation::Render) == S_OK && candidate.msg.delay == 50);
  candidate.exit();
  assert(candidate.msg.sceneExitCode == 0);
  assert(WaitForSingleObject(active.done.value, 0) == WAIT_TIMEOUT);
  assert(active.call(Operation::Event) == S_OK);
  assert(active.call(Operation::Render) == S_OK && active.msg.delay == 12);
  active.exit();
  // Static and paced scenes both trim once after the last synchronous preview.
  // The worker may no longer read or write the mailbox while waiting.
  Handle trimmed{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
  Handle pacedTrimmed{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
  TestTarget target{nullptr, S_OK, trimmed.value};
  TestTarget pacedTarget{nullptr, S_OK, pacedTrimmed.value};
  Channel idle(-1, &target);
  Channel paced(40, &pacedTarget);
  assert(idle.call(Operation::Initialize) == S_OK);
  assert(paced.call(Operation::Initialize) == S_OK);
  idle.msg.previewReady = 1;
  assert(idle.call(Operation::Render) == S_OK);
  idle.msg.previewReady = 0;
  paced.msg.previewReady = 1;
  assert(paced.call(Operation::Render) == S_OK && paced.msg.delay == 40);
  paced.msg.type = A75_KEY_DOWN;
  assert(paced.call(Operation::Event) == S_OK);
  assert(paced.call(Operation::Render) == S_OK && paced.msg.delay == 41);
  paced.msg.previewReady = 0;
  assert(WaitForSingleObject(trimmed.value, 100) == WAIT_TIMEOUT);
  assert(WaitForSingleObject(pacedTrimmed.value, 0) == WAIT_TIMEOUT);
  assert(WaitForSingleObject(trimmed.value, 4000) == WAIT_OBJECT_0);
  assert(WaitForSingleObject(pacedTrimmed.value, 4000) == WAIT_OBJECT_0);
  assert(idle.msg.previewReady == 0 && idle.call(Operation::HitTest) == S_OK);
  assert(paced.msg.previewReady == 0 && paced.call(Operation::Event) == S_OK);
  assert(paced.call(Operation::Render) == S_OK && paced.msg.delay == 42);
  paced.exit();
  idle.exit();
  auto malformedOwner = std::make_unique<Channel>(10);
  auto &malformed = *malformedOwner;
  assert(malformed.call(Operation::Render) == E_INVALIDARG);
  assert(WaitForSingleObject(malformed.done.value, 1000) == WAIT_OBJECT_0);
  assert(malformed.msg.sceneExitCode == 5);
  auto twiceOwner = std::make_unique<Channel>(10);
  auto &doubleInit = *twiceOwner;
  assert(doubleInit.call(Operation::Initialize) == S_OK);
  assert(doubleInit.call(Operation::Initialize) == E_INVALIDARG);
  assert(WaitForSingleObject(doubleInit.done.value, 1000) == WAIT_OBJECT_0);
  std::cout << "two scene channel callback/state ownership and retirement passed\n";
}
