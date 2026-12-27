#pragma once
#include "PreviewPixels.h"
#include <d3d11.h>
#include <wrl/client.h>
#include <memory>
#include <string>

namespace action75 {
// One short lease per visible stage. A slow or closed reader cannot stall Present.
class LiveFrames {
  // Preserve the legacy prefix. The v2 reader checks the lease (including
  // revocation) and the number of the actual submitted frame, not poll count.
  struct Shared {
    LONG sequence;
    PreviewPixels frame;
    LONG live;
    uint64_t epoch, revision, submitted;
  };
  static_assert(sizeof(Shared) == sizeof(PreviewPixels) + 32);
  static uint64_t initialEpoch() {
    GUID guid{};
    uint64_t value = 0;
    if (SUCCEEDED(CoCreateGuid(&guid))) std::memcpy(&value, &guid, sizeof(value));
    return value;
  }
  uint64_t epoch_ = initialEpoch(), revision_ = 0;
  HANDLE mapping_ = nullptr, mutex_ = nullptr;
  Shared *shared_ = nullptr;
  std::wstring name_;
  std::string pack_;
  ULONGLONG expires_ = 0, next_ = 0;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> staging_;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
  UINT width_ = 0, height_ = 0;
  bool started_ = false, copied_ = false;
  uint64_t previous_ = 0, pending_ = 0;
  std::unique_ptr<PreviewPixels> retry_;

  template<class F> bool publish(uint64_t frame, F write) {
    if (!shared_ || !frame || frame <= shared_->submitted) return true;
    const auto lock = WaitForSingleObject(mutex_, 0);
    if (lock != WAIT_OBJECT_0 && lock != WAIT_ABANDONED) return false;
    write(shared_->frame);
    shared_->submitted = frame;
    if (!InterlockedIncrement(&shared_->sequence)) InterlockedIncrement(&shared_->sequence);
    ReleaseMutex(mutex_);
    return true;
  }
public:
  LiveFrames() = default;
  LiveFrames(const LiveFrames &) = delete;
  LiveFrames &operator=(const LiveFrames &) = delete;
  ~LiveFrames() { close(); }
  uint64_t epoch() const { return epoch_; }
  bool matches(const std::wstring &name) const { return shared_ && name == name_; }
  void invalidate() {
    close();
    if (epoch_) ++epoch_;
  }
  void close() {
    if (shared_) {
      // Closing our handle does not revoke a reader's own mapped view.
      // Tombstone it without waiting for a reader holding the mutex.
      InterlockedExchange(&shared_->live, 0);
      InterlockedExchange(&shared_->sequence, 0);
      UnmapViewOfFile(shared_);
    }
    if (mapping_) CloseHandle(mapping_);
    if (mutex_) CloseHandle(mutex_);
    shared_ = nullptr;
    mapping_ = mutex_ = nullptr;
    name_.clear();
    started_ = copied_ = false;
    previous_ = pending_ = 0;
    retry_.reset();
    staging_.Reset();
    context_.Reset();
  }
  bool active(const std::string &pack) const {
    return shared_ && pack == pack_ && GetTickCount64() < expires_;
  }
  const std::wstring &open(const std::string &pack, uint64_t revision = 0) {
    if (!active(pack) || revision != revision_) {
      close();
      if (!epoch_) return name_;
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
      shared_->epoch = epoch_;
      shared_->revision = revision_ = revision;
      InterlockedExchange(&shared_->live, 2);
      pack_ = pack;
      next_ = 0;
    }
    expires_ = GetTickCount64() + 2000;
    return name_;
  }
  bool beginFrame() {
    started_ = shared_ != nullptr;
    return started_ && GetTickCount64() >= next_;
  }
  void requested() { next_ = GetTickCount64() + 28; }

  // A reader can renew a static lease indefinitely. Keep its published
  // pixels and identity, but let the full-size staging texture go once
  // no transfer or reader-lock retry needs it. Called on the maintenance tick.
  bool releaseIdleReadback(ULONGLONG now) noexcept {
    if ((!staging_ && !context_ && !retry_) || started_ || copied_ || pending_ || now < next_ + 2000)
      return false;
    retry_.reset();
    staging_.Reset();
    context_.Reset();
    return true;
  }

  // The caller owns the final Present decision. A GPU copy is provisional
  // until this call; even successful HRESULTs such as OCCLUDED do not count.
  void complete(HRESULT result, uint64_t frame, const PreviewPixels *pixels = nullptr,
                bool delayed = false) {
    if (!started_) return;
    started_ = false;
    const uint64_t accepted = result == S_OK ? frame : 0;
    const auto sample = delayed ? previous_ : accepted;
    previous_ = accepted;
    if (copied_) {
      copied_ = false;
      pending_ = accepted;
    } else if (pixels && sample) {
      pending_ = 0;
      if (!publish(sample, [&](PreviewPixels &out) { out = *pixels; })) {
        // Only a contended final/static frame needs storage beyond the
        // mailbox lifetime. New frames supersede this one in place.
        if (!retry_) retry_.reset(new (std::nothrow) PreviewPixels);
        if (retry_) {
          *retry_ = *pixels;
          pending_ = sample;
        }
      }
    }
  }
  void poll() {
    if (!pending_) return;
    if (retry_) {
      if (publish(pending_, [&](PreviewPixels &out) { out = *retry_; })) pending_ = 0;
      return;
    }
    D3D11_MAPPED_SUBRESOURCE data{};
    const auto result = context_->Map(staging_.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &data);
    if (result == DXGI_ERROR_WAS_STILL_DRAWING) return;
    if (FAILED(result)) { pending_ = 0; return; }
    if (publish(pending_, [&](PreviewPixels &out) {
      out.sample(static_cast<const BYTE *>(data.pData), data.RowPitch, width_, height_);
    })) pending_ = 0;
    context_->Unmap(staging_.Get(), 0);
  }
  void copy(ID3D11DeviceContext *ctx, ID3D11Texture2D *target, bool last) {
    if (!started_ || !ctx || !target || (!last && GetTickCount64() < next_)) return;
    D3D11_TEXTURE2D_DESC desc{};
    target->GetDesc(&desc);
    if (ctx != context_.Get() || desc.Width != width_ || desc.Height != height_) {
      staging_.Reset();
      pending_ = 0;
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
    retry_.reset();
    pending_ = 0;
    ctx->CopyResource(staging_.Get(), target);
    copied_ = true;
    requested();
  }
};
} // namespace action75
