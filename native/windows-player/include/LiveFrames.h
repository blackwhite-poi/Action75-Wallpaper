#pragma once
#include "PreviewPixels.h"
#include <d3d11.h>
#include <wrl/client.h>
#include <string>

namespace action75 {
// One short lease per visible stage. A slow or closed reader cannot stall Present.
class LiveFrames {
  struct Shared { DWORD sequence; PreviewPixels frame; };
  HANDLE mapping_ = nullptr, mutex_ = nullptr;
  Shared *shared_ = nullptr;
  std::wstring name_;
  std::string pack_;
  ULONGLONG expires_ = 0, next_ = 0;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> staging_;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
  UINT width_ = 0, height_ = 0;
  bool pending_ = false;

  template<class F> void publish(F write) {
    if (!shared_) return;
    const auto lock = WaitForSingleObject(mutex_, 0);
    if (lock != WAIT_OBJECT_0 && lock != WAIT_ABANDONED) return;
    write(shared_->frame);
    ++shared_->sequence;
    ReleaseMutex(mutex_);
  }
public:
  ~LiveFrames() { close(); }
  void close() {
    staging_.Reset();
    context_.Reset();
    pending_ = false;
    if (shared_) UnmapViewOfFile(shared_);
    if (mapping_) CloseHandle(mapping_);
    if (mutex_) CloseHandle(mutex_);
    shared_ = nullptr;
    mapping_ = mutex_ = nullptr;
    name_.clear();
  }
  bool active(const std::string &pack) const {
    return shared_ && pack == pack_ && GetTickCount64() < expires_;
  }
  const std::wstring &open(const std::string &pack) {
    if (!active(pack)) {
      close();
      GUID id{};
      wchar_t token[48]{};
      if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, token, 48)) return name_;
      name_ = std::wstring(L"Local\\Action75Frame-") + token;
      mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), name_.c_str());
      if (!mapping_ || GetLastError() == ERROR_ALREADY_EXISTS) { close(); return name_; }
      mutex_ = CreateMutexW(nullptr, FALSE, (name_ + L"-guard").c_str());
      if (!mutex_ || GetLastError() == ERROR_ALREADY_EXISTS) { close(); return name_; }
      shared_ = static_cast<Shared *>(MapViewOfFile(mapping_, FILE_MAP_WRITE, 0, 0, sizeof(Shared)));
      if (!shared_) { close(); return name_; }
      pack_ = pack;
      next_ = 0;
    }
    expires_ = GetTickCount64() + 2000;
    return name_;
  }
  bool due() const { return GetTickCount64() >= next_; }
  void requested() { next_ = GetTickCount64() + 28; }
  void submit(const PreviewPixels &frame) {
    publish([&](PreviewPixels &out) { std::memcpy(&out, &frame, sizeof(frame)); });
  }
  void poll() {
    if (!pending_) return;
    D3D11_MAPPED_SUBRESOURCE data{};
    const auto result = context_->Map(staging_.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &data);
    if (result == DXGI_ERROR_WAS_STILL_DRAWING) return;
    pending_ = false;
    if (FAILED(result)) return;
    publish([&](PreviewPixels &out) {
      out.sample(static_cast<const BYTE *>(data.pData), data.RowPitch, width_, height_);
    });
    context_->Unmap(staging_.Get(), 0);
  }
  void copy(ID3D11DeviceContext *ctx, ID3D11Texture2D *target, bool last) {
    if (!ctx || !target || (!last && !due())) return;
    D3D11_TEXTURE2D_DESC desc{};
    target->GetDesc(&desc);
    if (ctx != context_.Get() || desc.Width != width_ || desc.Height != height_) {
      staging_.Reset();
      pending_ = false;
      context_ = ctx;
      width_ = desc.Width;
      height_ = desc.Height;
    }
    if (!staging_) {
      desc.Usage = D3D11_USAGE_STAGING;
      desc.BindFlags = desc.MiscFlags = 0;
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      Microsoft::WRL::ComPtr<ID3D11Device> device;
      ctx->GetDevice(&device);
      if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging_))) return;
    }
    if (pending_ && !last) return;
    ctx->CopyResource(staging_.Get(), target);
    pending_ = true;
    requested();
  }
};
} // namespace action75
