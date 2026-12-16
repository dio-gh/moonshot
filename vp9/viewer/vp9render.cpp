#define WIN32_LEAN_AND_MEAN
#include "vp9render.h"

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <d3d12.h>
#include <dxgi1_5.h>
#include <objidl.h>
#include <gdiplus.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

// Reuse the CPU canvas between WM_SIZE messages. Only the active client
// rectangle is drawn or copied to the output.
static void reserve_canvas(UINT* width, UINT* height, UINT old_width, UINT old_height) {
  const UINT wanted_width = *width, wanted_height = *height;
  const UINT reserve_width = wanted_width > old_width ? old_width + old_width / 2 : old_width;
  const UINT reserve_height = wanted_height > old_height ? old_height + old_height / 2 : old_height;
  const UINT next_width = max(wanted_width, reserve_width);
  const UINT next_height = max(wanted_height, reserve_height);
  if (next_width <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
      next_height <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
      static_cast<uint64_t>(next_width) * next_height <= 8192ULL * 8192) {
    *width = next_width;
    *height = next_height;
  }
}

class flip_presenter {
 public:
  ~flip_presenter();
  bool prepare_device();
  bool bind_window(HWND window, UINT width, UINT height, bool uncapped, bool moving);
  HRESULT set_moving(bool moving) { return swap_chain_->SetMaximumFrameLatency(moving ? 2 : 1); }
  bool ready();
  int wait_reason() const { return wait_reason_; }
  bool prerolled() const;
  HRESULT present(const BYTE* pixels, UINT width, UINT height, UINT stride, uint32_t* id);
  bool statistics(vp9_present_statistics* stats);
  bool device_removed() const { return device_ && FAILED(device_->GetDeviceRemovedReason()); }
#ifdef VP9_RENDER_TEST
  void simulate_device_loss() { error_ = DXGI_ERROR_DEVICE_REMOVED; }
  unsigned upload_allocations = 0;
  unsigned queue_depth() const {
    UINT depth = 0;
    return SUCCEEDED(swap_chain_->GetMaximumFrameLatency(&depth)) ? depth : 0;
  }
#endif

 private:
  // Keep a drawing buffer available when DWM queues a second flip during a
  // native window move. Ordinary playback still has a one-frame queue.
  static constexpr UINT buffer_count = 3;
  static constexpr DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM;

  bool get_back_buffers(UINT width, UINT height);
  bool prepare_upload(UINT width, UINT height);

  ComPtr<ID3D12Device> device_;
  ComPtr<ID3D12CommandQueue> queue_;
  ComPtr<IDXGISwapChain3> swap_chain_;
  ComPtr<ID3D12Resource> back_buffers_[buffer_count];
  ComPtr<ID3D12Resource> upload_;
  ComPtr<ID3D12CommandAllocator> commands_;
  ComPtr<ID3D12GraphicsCommandList> copy_;
  ComPtr<ID3D12Fence> fence_;
  HANDLE ready_ = nullptr;
  HANDLE completed_ = nullptr;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout_{};
  UINT64 upload_capacity_ = 0;
  BYTE* mapped_ = nullptr;
  uint64_t fence_value_ = 0;
  UINT flags_ = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
  UINT width_ = 0, height_ = 0;
  UINT last_statistics_ = 0;
  UINT last_preroll_submission_ = 0;
  UINT previous_refresh_ = 0;
  UINT consecutive_flips_ = 0, preroll_submissions_ = 0;
  HRESULT error_ = S_OK;
  bool slot_ = false;
  bool uncapped_ = false;
  int wait_reason_ = 0;  // Why ready() last failed: 1 copy fence, 2 frame latency slot.
};

flip_presenter::~flip_presenter() {
  if (fence_ && fence_->GetCompletedValue() < fence_value_ &&
      SUCCEEDED(fence_->SetEventOnCompletion(fence_value_, completed_))) {
    // At most a single copy is in flight. Leave time for the driver to reset.
    WaitForSingleObject(completed_, 2500);
  }
  if (ready_) CloseHandle(ready_);
  if (completed_) CloseHandle(completed_);
}

bool flip_presenter::prepare_device() {
  // Keep the system module loaded until process exit, including on systems
  // where the required device is unavailable and the window uses GDI.
  static const HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  const auto create_device = d3d12 ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(
      GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
  if (!create_device || FAILED(create_device(nullptr, D3D_FEATURE_LEVEL_11_0,
                                              IID_PPV_ARGS(&device_)))) return false;

  D3D12_COMMAND_QUEUE_DESC queue{};
  queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  if (FAILED(device_->CreateCommandQueue(&queue, IID_PPV_ARGS(&queue_))) ||
      FAILED(device_->CreateCommandAllocator(queue.Type, IID_PPV_ARGS(&commands_))) ||
      FAILED(device_->CreateCommandList(0, queue.Type, commands_.Get(), nullptr,
                                         IID_PPV_ARGS(&copy_))) ||
      FAILED(copy_->Close()) ||
      FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) return false;
  completed_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  return completed_ != nullptr;
}

bool flip_presenter::bind_window(HWND window, UINT width, UINT height, bool uncapped, bool moving) {
  ComPtr<IDXGIFactory2> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
  uncapped_ = uncapped;
  if (uncapped_) {
    ComPtr<IDXGIFactory5> features;
    BOOL tearing = FALSE;
    if (SUCCEEDED(factory.As(&features)) &&
        SUCCEEDED(features->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                                               &tearing, sizeof tearing)) && tearing) {
      flags_ |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }
  }
  DXGI_SWAP_CHAIN_DESC1 descriptor{};
  descriptor.Width = width;
  descriptor.Height = height;
  descriptor.Format = format;
  descriptor.SampleDesc.Count = 1;
  descriptor.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  descriptor.BufferCount = buffer_count;
  // The CPU has already scaled and letterboxed the image. Keep 1:1 pixels
  // even when a window resize arrives before the next submission.
  descriptor.Scaling = DXGI_SCALING_NONE;
  descriptor.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  descriptor.Flags = flags_;
  ComPtr<IDXGISwapChain1> swap_chain;
  if (FAILED(factory->CreateSwapChainForHwnd(queue_.Get(), window, &descriptor,
                                             nullptr, nullptr, &swap_chain)) ||
      FAILED(swap_chain.As(&swap_chain_)) ||
      FAILED(set_moving(moving))) return false;
  factory->MakeWindowAssociation(window, DXGI_MWA_NO_WINDOW_CHANGES);
  ready_ = swap_chain_->GetFrameLatencyWaitableObject();
  if (!ready_) return false;
  UINT support = 0;
  const auto sdr = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
  if (SUCCEEDED(swap_chain_->CheckColorSpaceSupport(sdr, &support)) &&
      (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)) swap_chain_->SetColorSpace1(sdr);
  return get_back_buffers(width, height) && prepare_upload(width, height);
}

bool flip_presenter::get_back_buffers(UINT width, UINT height) {
  if (width_ || height_) {
    for (auto& buffer : back_buffers_) buffer.Reset();
    if (FAILED(swap_chain_->ResizeBuffers(buffer_count, width, height, format, flags_))) return false;
  }
  for (UINT i = 0; i < buffer_count; ++i) {
    if (FAILED(swap_chain_->GetBuffer(i, IID_PPV_ARGS(&back_buffers_[i])))) return false;
  }
  width_ = width;
  height_ = height;
  return true;
}

bool flip_presenter::prepare_upload(UINT width, UINT height) {
  D3D12_RESOURCE_DESC target = back_buffers_[0]->GetDesc();
  target.Width = width;
  target.Height = height;
  UINT64 length = 0;
  device_->GetCopyableFootprints(&target, 0, 1, 0, &layout_, nullptr, nullptr, &length);
  if (!length || length == UINT64_MAX) return false;
  if (length <= upload_capacity_) return true;

  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_UPLOAD;
  heap.CreationNodeMask = heap.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC staging{};
  staging.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  staging.Width = max(length, min(upload_capacity_ + upload_capacity_ / 2, 8192ULL * 8192 * 4));
  staging.Height = staging.DepthOrArraySize = staging.MipLevels = staging.SampleDesc.Count = 1;
  staging.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  D3D12_RANGE read{0, 0};
  void* memory = nullptr;
  ComPtr<ID3D12Resource> replacement;
  if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &staging,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&replacement))) ||
      FAILED(replacement->Map(0, &read, &memory))) return false;
  upload_.Swap(replacement);
#ifdef VP9_RENDER_TEST
  ++upload_allocations;
#endif
  upload_capacity_ = staging.Width;
  mapped_ = static_cast<BYTE*>(memory);
  return true;
}

bool flip_presenter::ready() {
  if (FAILED(error_)) return true;
  const uint64_t completed = fence_->GetCompletedValue();
  if (completed == UINT64_MAX) {
    error_ = DXGI_ERROR_DEVICE_REMOVED;
    return true;
  }
  if (completed < fence_value_) {
    wait_reason_ = 1;
    return false;
  }
  if (uncapped_) return true;
  // The DXGI wait consumes the indication. Keep it until Present submits a flip.
  if (!slot_) {
    DWORD wait = WaitForSingleObject(ready_, 0);
    slot_ = wait == WAIT_OBJECT_0;
    if (wait == WAIT_FAILED) error_ = HRESULT_FROM_WIN32(GetLastError());
  }
  wait_reason_ = slot_ || FAILED(error_) ? 0 : 2;
  return slot_ || FAILED(error_);
}

HRESULT flip_presenter::present(const BYTE* pixels, UINT width, UINT height, UINT stride,
                                uint32_t* id) {
  if (!ready()) return DXGI_ERROR_WAS_STILL_DRAWING;
  if (FAILED(error_)) return error_;
  const bool resized = width != width_ || height != height_;
  if (resized && !prepare_upload(width, height)) return E_FAIL;
  HRESULT hr = commands_->Reset();
  if (FAILED(hr)) return hr;
  hr = copy_->Reset(commands_.Get(), nullptr);
  if (FAILED(hr)) return hr;

  const size_t row_bytes = static_cast<size_t>(width) * 4;
  BYTE* destination = mapped_ + layout_.Offset;
  if (layout_.Footprint.RowPitch == row_bytes && stride == row_bytes) {
    memcpy(destination, pixels, static_cast<size_t>(stride) * height);
  } else {
    for (UINT row = 0; row < height; ++row) {
      memcpy(destination + row * static_cast<size_t>(layout_.Footprint.RowPitch),
             pixels + row * static_cast<size_t>(stride), row_bytes);
    }
  }
  // Keep the previous presented surface available while preparing the complete
  // replacement image. Only the swap buffers depend on the exact client size.
  if (resized && !get_back_buffers(width, height)) return E_FAIL;
  D3D12_TEXTURE_COPY_LOCATION output{}, input{};
  output.pResource = back_buffers_[swap_chain_->GetCurrentBackBufferIndex()].Get();
  output.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  input.pResource = upload_.Get();
  input.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  input.PlacedFootprint = layout_;
  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Transition = {output.pResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST};
  copy_->ResourceBarrier(1, &barrier);
  copy_->CopyTextureRegion(&output, 0, 0, 0, &input, nullptr);
  barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
  barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
  copy_->ResourceBarrier(1, &barrier);
  hr = copy_->Close();
  if (FAILED(hr)) return hr;

  ID3D12CommandList* lists[] = {copy_.Get()};
  queue_->ExecuteCommandLists(1, lists);
  hr = queue_->Signal(fence_.Get(), ++fence_value_);
  if (FAILED(hr)) return hr;
  UINT present_flags = DXGI_PRESENT_DO_NOT_WAIT;
  if (flags_ & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) present_flags |= DXGI_PRESENT_ALLOW_TEARING;
  hr = swap_chain_->Present(uncapped_ ? 0 : 1, present_flags);
  if (hr == S_OK) {
    slot_ = false;
    bool priming = !prerolled();
    if (priming) ++preroll_submissions_;
    UINT count = 0;
    if ((id || priming) && SUCCEEDED(swap_chain_->GetLastPresentCount(&count))) {
      if (id) *id = count;
      if (priming) last_preroll_submission_ = count;
    }
  }
  return hr;
}

bool flip_presenter::prerolled() const {
  // Look for regular refresh feedback, with a bound on outputs where it is
  // sparse. Ordinary playback needs the same startup check at either depth.
  return uncapped_ || consecutive_flips_ >= 4 || preroll_submissions_ >= 12;
}

bool flip_presenter::statistics(vp9_present_statistics* stats) {
  DXGI_FRAME_STATISTICS sample{};
  if (FAILED(swap_chain_->GetFrameStatistics(&sample)) || !sample.PresentCount ||
      sample.PresentCount == last_statistics_ || !sample.SyncQPCTime.QuadPart) return false;
  if (!prerolled()) {
    if (sample.PresentCount != last_preroll_submission_) {
      consecutive_flips_ = 0;
    } else {
      consecutive_flips_ = sample.PresentCount - last_statistics_ == 1 &&
          sample.PresentRefreshCount - previous_refresh_ == 1 ? consecutive_flips_ + 1 : 1;
    }
    previous_refresh_ = sample.PresentRefreshCount;
  }
  last_statistics_ = sample.PresentCount;
  *stats = {sample.PresentCount, sample.PresentRefreshCount, sample.SyncRefreshCount,
            sample.SyncQPCTime.QuadPart, 0};
  return true;
}

struct axis_sample {
  int first;
  int last;
  unsigned weight;
};

struct bilinear_scaler {
  axis_sample* x;
  axis_sample* y;
  uint64_t* rows;
  int source_width;
  int source_height;
  int target_width;
  int target_height;
};

struct flip_preparation {
  volatile LONG references;
  volatile LONG ready;
  flip_presenter* presenter;
};

struct vp9_renderer {
  ULONG_PTR token;
  HDC memory;
  HBITMAP buffer;
  HGDIOBJ original;
  BYTE* pixels;
  int width;
  int height;
  UINT canvas_width;
  UINT canvas_height;
  bilinear_scaler scaler;
  flip_presenter* flip;
  flip_preparation* preparation;
  uint64_t retry_at;  // 0 allows first open. UINT64_MAX waits for a display change.
  uint32_t swap_chain_generation;
  bool force_gdi;
  bool uncapped;
  bool moving;
  bool used_device_retry;
};

static constexpr uint64_t device_retry_delay_ms = 1000;

static flip_presenter* prepare_flip() {
  flip_presenter* presenter = nullptr;
  try {
    presenter = new flip_presenter;
    if (presenter->prepare_device()) return presenter;
  } catch (...) {
  }
  delete presenter;
  return nullptr;
}

static void release_preparation(flip_preparation* work) {
  if (work && InterlockedDecrement(&work->references) == 0) {
    delete work->presenter;
    free(work);
  }
}

static DWORD WINAPI prepare_replacement(void* context) {
  auto* work = static_cast<flip_preparation*>(context);
  // GPU setup can be slow. The window thread continues to paint with GDI.
  work->presenter = prepare_flip();
  InterlockedExchange(&work->ready, 1);
  release_preparation(work);
  return 0;
}

static bool start_preparation(vp9_renderer* renderer) {
  auto* work = static_cast<flip_preparation*>(calloc(1, sizeof(flip_preparation)));
  if (!work) return false;
  work->references = 2;
  if (!QueueUserWorkItem(prepare_replacement, work, WT_EXECUTELONGFUNCTION)) {
    free(work);
    return false;
  }
  renderer->preparation = work;
  return true;
}

static void release_flip(struct vp9_renderer* renderer) {
  release_preparation(renderer->preparation);
  renderer->preparation = nullptr;
  delete renderer->flip;
  renderer->flip = nullptr;
}

static void stop_flip(struct vp9_renderer* renderer, bool device_lost) {
  release_flip(renderer);
  renderer->retry_at = UINT64_MAX;
  if (device_lost && !renderer->used_device_retry) {
    renderer->used_device_retry = true;
    renderer->retry_at = GetTickCount64() + device_retry_delay_ms;
  }
}

static void release_scaler(bilinear_scaler* scaler) {
  free(scaler->x);
  free(scaler->y);
  free(scaler->rows);
}

struct vp9_renderer* vp9_renderer_create(void) {
  auto* renderer = static_cast<vp9_renderer*>(calloc(1, sizeof(vp9_renderer)));
  if (!renderer) {
    return nullptr;
  }
  const Gdiplus::GdiplusStartupInput input;
  if (Gdiplus::GdiplusStartup(&renderer->token, &input, nullptr) != Gdiplus::Ok) {
    free(renderer);
    return nullptr;
  }
  return renderer;
}

void vp9_renderer_destroy(struct vp9_renderer* renderer) {
  if (!renderer) {
    return;
  }
  if (renderer->buffer) {
    SelectObject(renderer->memory, renderer->original);
    DeleteObject(renderer->buffer);
  }
  if (renderer->memory) {
    DeleteDC(renderer->memory);
  }
  release_scaler(&renderer->scaler);
  release_flip(renderer);
  Gdiplus::GdiplusShutdown(renderer->token);
  free(renderer);
}

void vp9_renderer_set_gdi(struct vp9_renderer* renderer, bool force) {
  if (!renderer) return;
  renderer->force_gdi = force;
  if (force) release_flip(renderer);
}

void vp9_renderer_set_uncapped(struct vp9_renderer* renderer, bool uncapped) {
  renderer->uncapped = uncapped;
}

void vp9_renderer_set_moving(struct vp9_renderer* renderer, bool moving) {
  if (renderer->moving == moving) return;
  renderer->moving = moving;
  if (renderer->flip) renderer->flip->set_moving(moving);
}

void vp9_renderer_display_changed(struct vp9_renderer* renderer) {
  if (!renderer || renderer->force_gdi) return;
  renderer->used_device_retry = false;
  if (!renderer->flip) {
    release_flip(renderer);
    renderer->retry_at = GetTickCount64();
  }
}

bool vp9_renderer_retry_due(const struct vp9_renderer* renderer) {
  return renderer && !renderer->force_gdi && !renderer->flip && renderer->retry_at &&
         GetTickCount64() >= renderer->retry_at && (!renderer->preparation ||
         InterlockedCompareExchange(&renderer->preparation->ready, 0, 0));
}

uint32_t vp9_renderer_swap_chain_generation(const struct vp9_renderer* renderer) {
  return vp9_renderer_is_d3d12(renderer) ? renderer->swap_chain_generation : 0;
}

bool vp9_renderer_is_d3d12(const struct vp9_renderer* renderer) {
  return renderer && renderer->flip;
}

static bool startup_pending(const vp9_renderer* renderer);

bool vp9_renderer_ready(struct vp9_renderer* renderer) {
  if (!vp9_renderer_is_d3d12(renderer)) return !startup_pending(renderer);
  return renderer->flip->ready();
}

int vp9_renderer_wait_reason(const struct vp9_renderer* renderer) {
  return vp9_renderer_is_d3d12(renderer) ? renderer->flip->wait_reason() : 0;
}

bool vp9_renderer_prerolled(const struct vp9_renderer* renderer) {
  return !vp9_renderer_is_d3d12(renderer) || renderer->flip->prerolled();
}

bool vp9_renderer_statistics(struct vp9_renderer* renderer, vp9_present_statistics* stats) {
  if (!stats || !vp9_renderer_is_d3d12(renderer) || !renderer->flip->statistics(stats)) return false;
  stats->swap_chain_generation = renderer->swap_chain_generation;
  return true;
}

HDC vp9_renderer_begin(struct vp9_renderer* renderer, HDC window,
                       int width, int height) {
  if (!renderer || !window || width <= 0 || height <= 0) return nullptr;
  const auto draw_direct = [renderer]() -> HDC {
    if (renderer->flip || vp9_renderer_retry_due(renderer)) stop_flip(renderer, false);
    return nullptr;
  };
  if ((long long)width * height > 8192LL * 8192) return draw_direct();
  if (!renderer->memory) {
    renderer->memory = CreateCompatibleDC(window);
    if (!renderer->memory) return draw_direct();
  }
  renderer->width = width;
  renderer->height = height;
  if (static_cast<UINT>(width) <= renderer->canvas_width &&
      static_cast<UINT>(height) <= renderer->canvas_height) {
    return renderer->memory;
  }

  UINT canvas_width = width, canvas_height = height;
  reserve_canvas(&canvas_width, &canvas_height, renderer->canvas_width, renderer->canvas_height);
  BITMAPINFO info{};
  info.bmiHeader.biSize = sizeof(info.bmiHeader);
  info.bmiHeader.biWidth = static_cast<LONG>(canvas_width);
  info.bmiHeader.biHeight = -static_cast<LONG>(canvas_height);
  info.bmiHeader.biPlanes = 1;
  info.bmiHeader.biBitCount = 32;
  info.bmiHeader.biCompression = BI_RGB;
  void* pixels = nullptr;
  HBITMAP buffer = CreateDIBSection(window, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
  if (!buffer) return draw_direct();
  HGDIOBJ previous = SelectObject(renderer->memory, buffer);
  if (!previous || previous == HGDI_ERROR) {
    DeleteObject(buffer);
    return draw_direct();
  }
  if (renderer->buffer) {
    DeleteObject(renderer->buffer);
  } else {
    renderer->original = previous;
  }
  renderer->buffer = buffer;
  renderer->pixels = static_cast<BYTE*>(pixels);
  renderer->canvas_width = canvas_width;
  renderer->canvas_height = canvas_height;
  return renderer->memory;
}

static void sample_axis(axis_sample* samples, int source, int target) {
  for (int i = 0; i < target; ++i) {
    // Sample at pixel centers. Clamp outside the source to its nearest edge.
    int64_t q8 = ((2LL * i + 1) * source * 128 + target / 2) / target - 128;
    if (q8 < 0) q8 = 0;
    const int64_t edge = (source - 1LL) * 256;
    if (q8 > edge) q8 = edge;
    int first = static_cast<int>(q8 / 256);
    samples[i] = {first, first + (first < source - 1), static_cast<unsigned>(q8 % 256)};
  }
}

static bool configure_scaler(bilinear_scaler* scaler, int sw, int sh, int tw, int th) {
  if (scaler->source_width == sw && scaler->source_height == sh &&
      scaler->target_width == tw && scaler->target_height == th) return true;
  bilinear_scaler next = {
      static_cast<axis_sample*>(malloc(tw * sizeof(axis_sample))),
      static_cast<axis_sample*>(malloc(th * sizeof(axis_sample))),
      static_cast<uint64_t*>(malloc(2 * tw * sizeof(uint64_t))), sw, sh, tw, th};
  if (!next.x || !next.y || !next.rows) {
    release_scaler(&next);
    return false;
  }
  sample_axis(next.x, sw, tw);
  sample_axis(next.y, sh, th);
  release_scaler(scaler);
  *scaler = next;
  return true;
}

static uint64_t widen_pixel(uint32_t pixel) {
  // Four independent 16-bit lanes hold the horizontal Q8 result.
  return (pixel & UINT32_C(0xff)) | ((static_cast<uint64_t>(pixel) & 0xff00) << 8) |
         ((static_cast<uint64_t>(pixel) & 0xff0000) << 16) |
         ((static_cast<uint64_t>(pixel) & 0xff000000) << 24);
}

static void filter_row(uint64_t* target, const uint32_t* source,
                       const bilinear_scaler* scaler) {
  for (int x = 0; x < scaler->target_width; ++x) {
    const axis_sample sample = scaler->x[x];
    target[x] = widen_pixel(source[sample.first]) * (256 - sample.weight) +
                widen_pixel(source[sample.last]) * sample.weight;
  }
}

static void blend_rows(uint32_t* target, const uint64_t* first, const uint64_t* last,
                       int width, unsigned weight) {
  constexpr uint64_t pair = UINT64_C(0x0000ffff0000ffff);
  constexpr uint64_t round = UINT64_C(0x0000800000008000);
  const unsigned other = 256 - weight;
  for (int x = 0; x < width; ++x) {
    uint64_t bgra = first[x], next = last[x];
    uint64_t blue_red = ((bgra & pair) * other + (next & pair) * weight + round) >> 16;
    uint64_t green_alpha = (((bgra >> 16) & pair) * other +
                            ((next >> 16) & pair) * weight + round) >> 16;
    target[x] = static_cast<uint32_t>(
        (blue_red & 0xff) | ((green_alpha & 0xff) << 8) |
        ((blue_red >> 16) & 0xff0000) | ((green_alpha >> 8) & 0xff000000));
  }
}

static void scale_pixels(const bilinear_scaler* scaler, uint32_t* target, int stride,
                         const uint32_t* source) {
  uint64_t* first = scaler->rows;
  uint64_t* last = first + scaler->target_width;
  int have_first = -1, have_last = -1;
  for (int y = 0; y < scaler->target_height; ++y) {
    const axis_sample sample = scaler->y[y];
    if (sample.first == have_last) {
      uint64_t* swap = first;
      first = last;
      last = swap;
      have_last = have_first;
      have_first = sample.first;
    }
    if (sample.first != have_first) {
      filter_row(first, source + static_cast<size_t>(sample.first) * scaler->source_width,
                 scaler);
      have_first = sample.first;
    }
    if (sample.last != sample.first && sample.last != have_last) {
      filter_row(last, source + static_cast<size_t>(sample.last) * scaler->source_width,
                 scaler);
      have_last = sample.last;
    }
    blend_rows(target, first, sample.last == sample.first ? first : last,
               scaler->target_width, sample.weight);
    target += stride;
  }
}

static void draw_with_gdiplus(HDC destination, const BYTE* bgra, int width, int height,
                             RECT box) {
  Gdiplus::Graphics graphics(destination);
  Gdiplus::Bitmap image(width, height, width * 4, PixelFormat32bppARGB,
                        const_cast<BYTE*>(bgra));
  Gdiplus::ImageAttributes edges;
  if (graphics.SetPageUnit(Gdiplus::UnitPixel) == Gdiplus::Ok &&
      graphics.SetCompositingMode(Gdiplus::CompositingModeSourceCopy) == Gdiplus::Ok &&
      graphics.SetInterpolationMode(Gdiplus::InterpolationModeBilinear) == Gdiplus::Ok &&
      graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf) == Gdiplus::Ok &&
      edges.SetWrapMode(Gdiplus::WrapModeTileFlipXY) == Gdiplus::Ok) {
    const Gdiplus::Rect target(box.left, box.top, box.right - box.left, box.bottom - box.top);
    graphics.DrawImage(&image, target, 0, 0, width, height, Gdiplus::UnitPixel, &edges);
  }
}

void vp9_renderer_draw(struct vp9_renderer* renderer, HDC destination,
                       const BYTE* bgra, int width, int height, RECT box) {
  if (!destination || !bgra || width <= 0 || width > INT_MAX / 4 || height <= 0 ||
      box.right <= box.left || box.bottom <= box.top) return;
  const int tw = box.right - box.left, th = box.bottom - box.top;
  const bool same_size = tw == width && th == height;
  if (!renderer || destination != renderer->memory || !renderer->pixels ||
      box.left < 0 || box.top < 0 || box.right > renderer->width ||
      box.bottom > renderer->height ||
      (!same_size && !configure_scaler(&renderer->scaler, width, height, tw, th))) {
    draw_with_gdiplus(destination, bgra, width, height, box);
    return;
  }

  // Flush pending GDI operations on this DIB before writing its memory.
  GdiFlush();
  uint32_t* pixels = reinterpret_cast<uint32_t*>(renderer->pixels);
  uint32_t* target = pixels + static_cast<size_t>(box.top) * renderer->canvas_width + box.left;
  if (same_size) {
    for (int y = 0; y < height; ++y) {
      memcpy(target, bgra, static_cast<size_t>(width) * 4);
      target += renderer->canvas_width;
      bgra += static_cast<size_t>(width) * 4;
    }
    return;
  }
  scale_pixels(&renderer->scaler, target, renderer->canvas_width,
               reinterpret_cast<const uint32_t*>(bgra));
}

// The device that vp9_renderer_prepare creates is still on its way.
static bool startup_pending(const vp9_renderer* renderer) {
  return renderer && !renderer->force_gdi && !renderer->flip && !renderer->retry_at &&
         renderer->preparation && !InterlockedCompareExchange(&renderer->preparation->ready, 0, 0);
}

void vp9_renderer_prepare(struct vp9_renderer* renderer) {
  if (renderer && !renderer->force_gdi && !renderer->flip && !renderer->preparation &&
      !renderer->retry_at) {
    start_preparation(renderer);
  }
}

static void open_flip(vp9_renderer* renderer, HWND target) {
  flip_presenter* presenter = nullptr;
  if (!renderer->retry_at) {
    auto* preparation = renderer->preparation;
    if (!preparation) {
      presenter = prepare_flip();
    } else {
      if (startup_pending(renderer)) return;
      presenter = preparation->presenter;
      preparation->presenter = nullptr;
      release_preparation(preparation);
      renderer->preparation = nullptr;
    }
  } else if (vp9_renderer_retry_due(renderer)) {
    auto* preparation = renderer->preparation;
    if (!preparation) {
      if (!start_preparation(renderer)) stop_flip(renderer, false);
      return;
    }
    presenter = preparation->presenter;
    preparation->presenter = nullptr;
    release_preparation(preparation);
    renderer->preparation = nullptr;
  } else {
    return;
  }

  // DXGI can send synchronous window messages while creating the swap chain.
  // Bind it on the HWND thread and publish the presenter only after success.
  if (presenter && presenter->bind_window(target, renderer->width, renderer->height,
                                          renderer->uncapped, renderer->moving)) {
    renderer->flip = presenter;
    renderer->retry_at = 0;
    ++renderer->swap_chain_generation;
  } else {
    delete presenter;
    stop_flip(renderer, false);
  }
}

enum vp9_render_result vp9_renderer_present(struct vp9_renderer* renderer,
    HWND target, HDC window, RECT dirty, bool has_picture, uint32_t* present_id) {
  if (present_id) *present_id = 0;
  if (!renderer->force_gdi) {
    if (!renderer->flip && has_picture) open_flip(renderer, target);
    if (renderer->flip) {
      GdiFlush();
      HRESULT hr = renderer->flip->present(renderer->pixels, renderer->width, renderer->height,
                                            renderer->canvas_width * 4, present_id);
      if (hr == S_OK) return VP9_RENDER_D3D12;
      if (hr == DXGI_ERROR_WAS_STILL_DRAWING || hr == DXGI_STATUS_OCCLUDED) return VP9_RENDER_BUSY;
      // The window can use GDI again once the flip chain has been released.
      const bool device_lost = hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
                               renderer->flip->device_removed();
      stop_flip(renderer, device_lost);
      InvalidateRect(target, nullptr, FALSE);
      dirty = {0, 0, renderer->width, renderer->height};
    }
  }
  BitBlt(window, dirty.left, dirty.top, dirty.right - dirty.left, dirty.bottom - dirty.top,
         renderer->memory, dirty.left, dirty.top, SRCCOPY);
  return VP9_RENDER_GDI;
}

#ifdef VP9_RENDER_TEST
bool vp9_renderer_test_device_loss(struct vp9_renderer* renderer) {
  if (!vp9_renderer_is_d3d12(renderer)) return false;
  renderer->flip->simulate_device_loss();
  return true;
}

unsigned vp9_renderer_test_queue_depth(const struct vp9_renderer* renderer) {
  return vp9_renderer_is_d3d12(renderer) ? renderer->flip->queue_depth() : 0;
}

unsigned vp9_renderer_test_upload_allocations(const struct vp9_renderer* renderer) {
  return vp9_renderer_is_d3d12(renderer) ? renderer->flip->upload_allocations : 0;
}
#endif

int vp9_renderer_save_png(const BYTE* bgra, int width, int height,
                          const wchar_t* path) {
  if (!bgra || width <= 0 || width > INT_MAX / 4 || height <= 0 || !path || !*path) {
    return Gdiplus::InvalidParameter;
  }
  Gdiplus::Bitmap image(width, height, width * 4, PixelFormat32bppARGB,
                        const_cast<BYTE*>(bgra));
  if (image.GetLastStatus() != Gdiplus::Ok) {
    return Gdiplus::GenericError;
  }
  static const CLSID png = {0x557cf406, 0x1a04, 0x11d3,
      {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};
  return image.Save(path, &png, nullptr);
}
