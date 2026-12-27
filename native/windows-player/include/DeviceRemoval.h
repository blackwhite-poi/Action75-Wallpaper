#pragma once
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <string>

namespace action75 {
// A value snapshot survives mailbox unmapping and destruction of the
// composition chain. A worker report is not evidence of host device loss.
struct DeviceRemoval {
  enum class Source { None, Host11, Host12, Composition, Worker };
  Source source = Source::None;
  std::uint64_t adapter = 0;
  HRESULT reason = S_OK;

  explicit operator bool() const noexcept { return source != Source::None; }
  static std::uint64_t luid(LUID id) noexcept {
    return (std::uint64_t(DWORD(id.HighPart)) << 32) | id.LowPart;
  }
  static DeviceRemoval host(Source owner, std::uint64_t adapter, HRESULT hr) noexcept {
    return FAILED(hr) ? DeviceRemoval{owner, adapter, hr} : DeviceRemoval{};
  }
  static DeviceRemoval worker(LUID id, LONG report) noexcept {
    // Older workers set a boolean flag and have no HRESULT to attribute.
    return report ? DeviceRemoval{Source::Worker, luid(id), FAILED(report) ? report : S_FALSE} : DeviceRemoval{};
  }
  std::string diagnostic() const {
    if (!*this)
      return "device_source=none";
    const auto name = source == Source::Composition ? "composition" : source == Source::Host12 ? "host-dx12" :
                      source == Source::Host11 ? "host-dx11" : "worker-dx12";
    char identity[96]{}, code[16]{};
    std::snprintf(identity, sizeof(identity), "device_source=%s adapter_luid=%lx:%lx", name,
                  DWORD(adapter >> 32), DWORD(adapter));
    std::snprintf(code, sizeof(code), "0x%08lX", DWORD(reason));
    return std::string(identity) + (source == Source::Worker ? " worker_removed_reason=" : " host_removed_reason=") +
           (FAILED(reason) ? code : "unknown");
  }
};
} // namespace action75
