#pragma once
/* Windows x64, D3D12, C ABI v2. A75Event and event IDs are shared with ABI v1.
 * All callbacks run serially in the isolated worker. Never throw across this ABI. */
#include "Action75Wallpaper.h"
#include <d3d12.h>

#define ACTION75_WALLPAPER_ABI12 2u

typedef struct A75Create12 {
  uint32_t size, width, height;
  ID3D12Device *device; /* Borrowed until destroy; same adapter as the player. */
  const wchar_t *pack_dir; /* Read-only package directory, NUL-terminated UTF-16. */
  const char *settings_json; /* Borrowed for create only: NUL-terminated UTF-8 object. */
  void *host;
  /* Available only during on_event. patch_json is a NUL-terminated UTF-8 object. */
  void (__cdecl *commit_settings)(void *host, const char *patch_json);
} A75Create12;

// Optional create-time diagnostics. A75Create12 keeps its original layout.
typedef enum A75InitPhase12 {
  A75_INIT12_PIPELINE,
  A75_INIT12_ASSET_DECODE,
  A75_INIT12_UPLOAD_PREPARE,
  A75_INIT12_GPU_RESOURCES,
  A75_INIT12_GPU_WAIT,
  A75_INIT12_PHASE_COUNT
} A75InitPhase12;

typedef struct A75Create12Diagnostics {
  A75Create12 create;
  void (__cdecl *trace)(void *host, uint32_t phase, uint32_t entering);
} A75Create12Diagnostics;

#ifdef __cplusplus
namespace action75 {
class InitTrace12 {
public:
  // Use only on the create callback thread and only until create returns.
  explicit InitTrace12(const A75Create12 *create) : previous_(current_) {
    current_ = create && create->size >= sizeof(A75Create12Diagnostics)
        ? reinterpret_cast<const A75Create12Diagnostics *>(create) : nullptr;
  }
  ~InitTrace12() { current_ = previous_; }
  InitTrace12(const InitTrace12 &) = delete;
  InitTrace12 &operator=(const InitTrace12 &) = delete;

  class Phase {
  public:
    explicit Phase(A75InitPhase12 phase) : phase_(phase), observer_(current_) {
      emit(1);
    }
    ~Phase() { emit(0); }
    Phase(const Phase &) = delete;
    Phase &operator=(const Phase &) = delete;

  private:
    void emit(uint32_t entering) const {
      if (observer_ && observer_->trace)
        observer_->trace(observer_->create.host, phase_, entering);
    }
    A75InitPhase12 phase_;
    const A75Create12Diagnostics *observer_;
  };

private:
  inline static thread_local const A75Create12Diagnostics *current_ = nullptr;
  const A75Create12Diagnostics *previous_;
};
} // namespace action75
#endif

typedef struct A75Frame12 {
  uint32_t size, width, height;
  double seconds;
  /* Borrowed for this call. Append commands; the worker closes and submits. */
  ID3D12GraphicsCommandList *commands;
  /* Single-sample RGBA8 UNORM, RENDER_TARGET on entry and return. */
  ID3D12Resource *target;
  D3D12_CPU_DESCRIPTOR_HANDLE rtv;
} A75Frame12;

typedef struct A75Wallpaper12 {
  uint32_t size, abi;
  void *(__cdecl *create)(const A75Create12 *);
  void (__cdecl *on_event)(void *, const A75Event *);
  /* The previous frame's GPU commands are complete before render/on_event.
   * The worker binds rtv, viewport and scissor. The author binds its PSOs,
   * heaps, root signatures etc. The author must fully draw/clear the frame.
   * Keep referenced resources alive until the next
   * callback or destroy. -1 sleeps until an event, 0 schedules the next frame,
   * positive values delay in ms, values below -1 fail the frame. */
  int32_t (__cdecl *render)(void *, const A75Frame12 *);
  void (__cdecl *destroy)(void *);
  int32_t (__cdecl *hit_test)(void *, float, float, uint32_t, uint32_t); /* Optional. */
} A75Wallpaper12;

#define ACTION75_INIT_TRACE_CREATE12 1u
typedef struct A75Wallpaper12Diagnostics {
  A75Wallpaper12 api;
  uint32_t create_diagnostics;
} A75Wallpaper12Diagnostics;

typedef const A75Wallpaper12 *(__cdecl *A75GetWallpaper12)(uint32_t abi);
#ifdef __cplusplus
namespace action75 {
constexpr A75Wallpaper12Diagnostics withInitTrace12(A75Wallpaper12 api) {
  api.size = sizeof(A75Wallpaper12Diagnostics);
  return {api, ACTION75_INIT_TRACE_CREATE12};
}
}
extern "C" {
#endif
#ifdef ACTION75_WALLPAPER12_EXPORTS
__declspec(dllexport)
#endif
const A75Wallpaper12 *__cdecl Action75GetWallpaper12(uint32_t abi);
#ifdef __cplusplus
}
#endif
