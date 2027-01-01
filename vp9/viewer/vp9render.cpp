#define WIN32_LEAN_AND_MEAN
#include "vp9render.h"
#include "vp9play.h"
#include "moon-trace.h"
#include <math.h>

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <d3d12.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <dcomp.h>
#include <objidl.h>
#include <gdiplus.h>
#include <wrl/client.h>
#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#endif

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

// A small layer, opaque except for the premultiplied waveform. The panel and the floating card are separate so a
// pointer move never needs a copy of the picture behind the previous card.
struct control_layer {
  ComPtr<IDCompositionVisual> visual;
  ComPtr<IDCompositionVirtualSurface> surface;
  UINT width = 0, height = 0;
  RECT area{};
  BYTE* previous = nullptr;
  size_t capacity = 0;
  control_layer() = default;
  control_layer(const control_layer&) = delete;
  control_layer& operator=(const control_layer&) = delete;
  ~control_layer() { free(previous); }
  void reset() {
    visual.Reset();
    surface.Reset();
    width = height = 0;
    area = {};
    free(previous);
    previous = nullptr;
    capacity = 0;
  }
};

// Compare the active rows only. These DIBs have spare columns and
// Win32 may have batched the text and thumbnail writes up to GdiFlush.
static RECT control_damage(const BYTE* old, const BYTE* pixels, UINT stride,
                           UINT width, UINT height) {
  const size_t row = static_cast<size_t>(width) * 4;
  UINT top = 0, bottom = height;
  if (old) {
    auto equal = [&](size_t i) { return !memcmp(old + i * row, pixels + i * stride, row); };
    while (top < bottom && equal(top)) ++top;
    while (bottom > top && equal(bottom - 1)) --bottom;
  }
  return {0, static_cast<LONG>(top), static_cast<LONG>(width), static_cast<LONG>(bottom)};
}

struct control_bitmap {
  HDC dc;
  HGDIOBJ original;
  HBITMAP buffer;
  BYTE* pixels;
  UINT width, height;
  RECT area;
};

class flip_presenter {
 public:
  ~flip_presenter();
  bool prepare_device(bool with_strip);
  bool bind_window(HWND window, UINT width, UINT height, bool uncapped, bool moving,
                   const RECT* picture, bool hdr_source);
  bool detach_window();
  bool composed() const { return visual_ != nullptr; }
  bool composition_valid() const {
#ifdef VP9_RENDER_TEST
    if (simulate_composition_loss) return false;
#endif
    BOOL valid = FALSE;
    return !composition_lost_ && SUCCEEDED(composition_->CheckDeviceState(&valid)) && valid;
  }
  bool place(RECT box, RECT strip = {}, HWND restore = nullptr,
             const BYTE* pixels = nullptr, UINT stride = 0);
  int64_t present_qpc() const { return present_return_.QuadPart; }
  bool has_strip() const { return strip_.visual != nullptr; }
  bool can_update() const { return strip_device_ && !composition_lost_; }
  bool paint_strip(HWND target, RECT strip, const BYTE* pixels, UINT stride,
                   const control_bitmap* hint = nullptr, const control_bitmap* wave = nullptr);
  HRESULT set_moving(bool moving) {
    return swap_chain_->SetMaximumFrameLatency(moving && !composed() ? 2 : 1);
  }
  void set_resizing(HWND window);
  bool ready();
  bool hdr10() const { return format_ == DXGI_FORMAT_R10G10B10A2_UNORM; }
  bool hdr_enabled(HWND window);
  void invalidate_display() { monitor_ = nullptr; refresh_signal_ = true; }
  bool stale_output();
  bool set_output(const vp9_play_frame* frame, UINT width, UINT height);
  int wait_reason() const { return wait_reason_; }
  bool prerolled() const;
  HRESULT present(const BYTE* pixels, UINT width, UINT height, UINT stride, uint32_t* id);
  bool statistics(vp9_present_statistics* stats);
  bool device_removed() const { return device_ && FAILED(device_->GetDeviceRemovedReason()); }
#ifdef VP9_RENDER_TEST
  void simulate_device_loss() { error_ = DXGI_ERROR_DEVICE_REMOVED; }
  unsigned upload_allocations = 0;
  unsigned resize_count = 0;
  bool reject_crop = false;
  bool cropped() const { return cropped_; }
  bool simulate_hdr = false;
  bool simulate_sdr = false;
  bool simulate_composition_loss = false;
  bool reject_hdr = false;
  bool capture = false;
  bool readback(uint32_t* pixels);
  ComPtr<ID3D12Resource> captured;
  unsigned queue_depth() const {
    UINT depth = 0;
    return SUCCEEDED(swap_chain_->GetMaximumFrameLatency(&depth)) ? depth : 0;
  }
#endif

 private:
  // Keep a drawing buffer available when DWM queues a second flip during a
  // native window move. Ordinary playback still has a one-frame queue.
  static constexpr UINT buffer_count = 3;
  DXGI_FORMAT format_ = DXGI_FORMAT_B8G8R8A8_UNORM;
  ComPtr<IDXGIFactory2> factory_;
  HMONITOR monitor_ = nullptr;
  ULONGLONG next_check_ = 0;
  bool hdr_enabled_ = false, have_metadata_ = false, refresh_signal_ = false;
  DXGI_HDR_METADATA_HDR10 metadata_{};

  bool get_back_buffers(UINT width, UINT height);
  bool resize_buffers(UINT width, UINT height);
  bool crop_buffers(UINT width, UINT height);
  bool prepare_upload(UINT width, UINT height);
  bool bind_composition(HWND window, IDXGIFactory2* factory, DXGI_SWAP_CHAIN_DESC1 descriptor,
                        RECT picture);
  void prepare_strip();
  bool open_layer(control_layer& layer, UINT width, UINT height);
  bool close_layer(control_layer& layer);
  bool fit_layer(control_layer& layer, RECT area);
  bool upload_layer(control_layer& layer, RECT area, const BYTE* pixels, UINT stride, bool& changed);

  ComPtr<ID3D12Device> device_;
  ComPtr<ID3D12CommandQueue> queue_;
  ComPtr<IDCompositionDevice> composition_;
  ComPtr<IDCompositionTarget> target_;
  ComPtr<IDCompositionVisual> root_, visual_;
  control_layer strip_, hint_, wave_;
  ComPtr<ID3D11Device> strip_device_;
  ComPtr<ID3D11DeviceContext> strip_context_;
  LARGE_INTEGER present_return_{};
  bool composition_lost_ = false;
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
  UINT reserve_width_ = 0, reserve_height_ = 0;
  bool cropped_ = false, declined_crop_ = false;
  UINT last_statistics_ = 0;
  // Only touched by an active numeric trace. Count repeated/empty reports
  // separately from API failures, without writing a record at every poll.
  UINT stale_polls_ = 0, failed_polls_ = 0;
  UINT last_preroll_submission_ = 0;
  int64_t prior_return_ = 0, latest_call_ = 0, confirmed_sync_ = 0;
  UINT previous_refresh_ = 0, previous_lag_ = 0;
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

bool flip_presenter::detach_window() {
  // The waitable handle and chain belong to the window thread. Drop them
  // before painting with GDI. A removed device returns UINT64_MAX here.
  // For a copy still in flight, leave all cleanup to the normal destructor.
  if (fence_ && fence_->GetCompletedValue() < fence_value_) return false;
  if (ready_) CloseHandle(ready_);
  ready_ = nullptr;
  for (auto& buffer : back_buffers_) buffer.Reset();
  target_.Reset();
  root_.Reset();
  strip_.reset();
  hint_.reset();
  wave_.reset();
  strip_context_.Reset();
  strip_device_.Reset();
  visual_.Reset();
  composition_.Reset();
  swap_chain_.Reset();
  factory_.Reset();
  return true;
}

bool flip_presenter::prepare_device(bool with_strip) {
  MS_TRACE(START_DEVICE, with_strip, 0, 0, 0);
  // Keep the system module loaded until process exit, including on systems
  // where the required device is unavailable and the window uses GDI.
  static const HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  MS_TRACE(START_D3D12_LOADED, d3d12 != nullptr, 0, 0, 0);
  const auto create_device = d3d12 ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(
      GetProcAddress(d3d12, "D3D12CreateDevice")) : nullptr;
  if (!create_device || FAILED(create_device(nullptr, D3D_FEATURE_LEVEL_11_0,
                                              IID_PPV_ARGS(&device_)))) return false;
  MS_TRACE(START_D3D12, with_strip, 0, 0, 0);

  D3D12_COMMAND_QUEUE_DESC queue{};
  queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  if (FAILED(device_->CreateCommandQueue(&queue, IID_PPV_ARGS(&queue_))) ||
      FAILED(device_->CreateCommandAllocator(queue.Type, IID_PPV_ARGS(&commands_))) ||
      FAILED(device_->CreateCommandList(0, queue.Type, commands_.Get(), nullptr,
                                         IID_PPV_ARGS(&copy_))) ||
      FAILED(copy_->Close()) ||
      FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) return false;
  completed_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  MS_TRACE(START_D3D_QUEUE, with_strip, completed_ != nullptr, 0, 0);
  if (completed_ && with_strip) prepare_strip();
  MS_TRACE(START_STRIP, with_strip, strip_device_.Get() != nullptr, 0, 0);
  return completed_ != nullptr;
}

// A flip carries its own transform to a fixed local rectangle. A resize
// changes only the visual mapping from that rectangle to the new viewport.
// Thus the old and new pictures fit even if the flip and the layout commit
// reach DWM in different refreshes. Move the previous strip in the same
// transaction, until the next regular paint supplies the new layout.
static constexpr float local_extent = 1024.0f;

bool flip_presenter::place(RECT box, RECT strip, HWND restore, const BYTE* pixels, UINT stride) {
  D2D_MATRIX_3X2_F m{};
  m._11 = static_cast<float>(box.right - box.left) / local_extent;
  m._22 = static_cast<float>(box.bottom - box.top) / local_extent;
  m._31 = static_cast<float>(box.left);
  m._32 = static_cast<float>(box.top);
  if (FAILED(visual_->SetTransform(m))) return false;
  if (!close_layer(hint_) || !close_layer(wave_)) return false;
  if (restore && pixels && strip_device_ && !IsRectEmpty(&strip)) {
    // paint_strip commits this transform with the new strip, or detaches
    // a failed strip and commits the picture alone for GDI fallback.
    paint_strip(restore, strip, pixels + static_cast<size_t>(strip.top) * stride, stride);
    return !composition_lost_;
  }
  if (has_strip()) {
    // Drop the surface across fullscreen. A later exit must not restore
    // stale controls from an earlier seek, file, or hover state.
    bool hide = IsRectEmpty(&strip);
    if (hide || !fit_layer(strip_, strip)) {
      if (!close_layer(strip_)) return false;
      if (!hide) strip_device_.Reset();  // Keep the video visual on failure.
    }
  }
  return SUCCEEDED(composition_->Commit());
}

// A DComp surface participates in the picture's Commit without generating
// another Present. Create its optional upload device on the existing device
// worker and use the same physical adapter even on hybrid systems.
void flip_presenter::prepare_strip() {
  static const HMODULE module = LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  MS_TRACE(START_D3D11_LOADED, module != nullptr, 0, 0, 0);
  const auto create = module ? reinterpret_cast<decltype(&D3D11CreateDevice)>(
      GetProcAddress(module, "D3D11CreateDevice")) : nullptr;
  ComPtr<IDXGIFactory4> factory;
  ComPtr<IDXGIAdapter> adapter;
  if (create && SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
      SUCCEEDED(factory->EnumAdapterByLuid(device_->GetAdapterLuid(), IID_PPV_ARGS(&adapter)))) {
    if (FAILED(create(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                      nullptr, 0, D3D11_SDK_VERSION, &strip_device_, nullptr, nullptr)))
      strip_device_.Reset();
  }
}

bool flip_presenter::open_layer(control_layer& layer, UINT width, UINT height) {
  ComPtr<IDXGIDevice> dxgi;
  ComPtr<IDCompositionDevice2> composition;
  ComPtr<IDCompositionSurfaceFactory> factory;
  ComPtr<IDCompositionVisual> strip;
  if (FAILED(composition_.As(&composition)) || FAILED(strip_device_.As(&dxgi)) ||
      FAILED(composition->CreateSurfaceFactory(dxgi.Get(), &factory)) ||
      FAILED(factory->CreateVirtualSurface(width, height, DXGI_FORMAT_B8G8R8A8_UNORM,
                                           &layer == &wave_ ? DXGI_ALPHA_MODE_PREMULTIPLIED :
                                                              DXGI_ALPHA_MODE_IGNORE, &layer.surface)) ||
      FAILED(composition_->CreateVisual(&strip)) ||
      FAILED(strip->SetBorderMode(DCOMPOSITION_BORDER_MODE_HARD)) ||
      // With a null reference TRUE inserts *behind* all siblings. Both
      // the floating card and the fullscreen panel overlap the video.
      FAILED(root_->AddVisual(strip.Get(), TRUE,
                              (&layer == &hint_ && wave_.visual) ? wave_.visual.Get() : visual_.Get()))) return false;
  layer.visual = strip;
  if (!strip_context_) strip_device_->GetImmediateContext(&strip_context_);
  layer.width = width;
  layer.height = height;
  return true;
}

bool flip_presenter::close_layer(control_layer& layer) {
  if (layer.visual && FAILED(root_->RemoveVisual(layer.visual.Get()))) return false;
  layer.reset();
  return true;
}

bool flip_presenter::fit_layer(control_layer& layer, RECT area) {
  D2D_MATRIX_3X2_F m{};
  m._11 = static_cast<float>(area.right - area.left) / layer.width;
  m._22 = static_cast<float>(area.bottom - area.top) / layer.height;
  m._31 = static_cast<float>(area.left);
  m._32 = static_cast<float>(area.top);
  layer.area = area;
  return SUCCEEDED(layer.visual->SetContent(layer.surface.Get())) &&
         SUCCEEDED(layer.visual->SetTransform(m));
}

bool flip_presenter::upload_layer(control_layer& layer, RECT area, const BYTE* pixels, UINT stride,
                                  bool& changed) {
  const UINT width = area.right - area.left, height = area.bottom - area.top;
  if (!layer.visual && !open_layer(layer, width, height)) return false;
  bool resize = width != layer.width || height != layer.height;
  if (resize) {
    if (FAILED(layer.surface->Resize(width, height))) return false;
    layer.width = width;
    layer.height = height;
  }
  if (resize || !EqualRect(&layer.area, &area)) {
    if (!fit_layer(layer, area)) return false;
    changed = true;
  }
  // A static rail can survive hundreds of video pictures. Moving the
  // same thumbnail needs a transform only. Cache loss or resize always
  // uploads the whole layer and never depends on old atlas contents.
  RECT dirty = control_damage(resize ? nullptr : layer.previous, pixels, stride, width, height);
  if (IsRectEmpty(&dirty)) return true;
  // Partial writes to the virtual surface can make unchanged glyphs
  // flicker after composition. Keep the unchanged-layer fast path, but
  // submit one complete bitmap whenever any row changes.
  dirty = RECT{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
  changed = true;
  // BeginDraw can return an atlas. Respect its offset and the canvas
  // pitch, and pair every successful BeginDraw with exactly one EndDraw.
  POINT origin{};
  ComPtr<IDXGISurface> surface;
  if (FAILED(layer.surface->BeginDraw(&dirty, IID_PPV_ARGS(&surface), &origin))) return false;
  const UINT rows = dirty.bottom - dirty.top;
  pixels += static_cast<size_t>(dirty.top) * stride;
  ComPtr<ID3D11Texture2D> texture;
  bool ok = SUCCEEDED(surface.As(&texture)) && origin.x >= 0 && origin.y >= 0;
  if (ok) {
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    ok = (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS) &&
         desc.Usage == D3D11_USAGE_DEFAULT && desc.SampleDesc.Count == 1 &&
         desc.Width >= width && desc.Height >= rows &&
         static_cast<UINT>(origin.x) <= desc.Width - width &&
         static_cast<UINT>(origin.y) <= desc.Height - rows;
  }
  if (ok) {
    UINT x = origin.x, y = origin.y;
    D3D11_BOX dst{x, y, 0, x + width, y + rows, 1};
    strip_context_->UpdateSubresource(texture.Get(), 0, &dst, pixels, stride, 0);
  }
  texture.Reset();
  surface.Reset();
  if (FAILED(layer.surface->EndDraw()) || !ok) return false;
  const size_t row = static_cast<size_t>(width) * 4;
  const size_t size = row * height;
  if (size > layer.capacity) {
    const size_t cap = (size + 65535) & ~size_t{65535};
    free(layer.previous);
    layer.previous = cap <= 4 * 1024 * 1024 ? static_cast<BYTE*>(malloc(cap)) : nullptr;
    layer.capacity = layer.previous ? cap : 0;
  }
  if (layer.previous) {
    BYTE* p = layer.previous + static_cast<size_t>(dirty.top) * row;
    for (size_t y = 0; y < rows; ++y) memcpy(p + y * row, pixels + y * stride, row);
  }
  return true;
}

bool flip_presenter::paint_strip(HWND target, RECT strip, const BYTE* pixels, UINT stride,
                                 const control_bitmap* hint, const control_bitmap* wave) {
  if (!can_update()) return false;
  bool ready = true;
  bool changed = !hint;  // A restore must also commit the video transform.
  if (IsRectEmpty(&strip)) {
    if (!has_strip() && !hint_.visual && !wave_.visual) return true;
    changed = true;
    ready = close_layer(strip_);
  } else if (!has_strip()) {
    // Erase any prior GDI controls even under the current picture. A later
    // maximize can expose that backing before the WM_SIZE repaint arrives.
    RECT client{};
    HDC dc = GetDC(target);
    if (dc) {
      ready = GetClientRect(target, &client) &&
              FillRect(dc, &client, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
      GdiFlush();
      ReleaseDC(target, dc);
    } else ready = false;
  }
  if (ready && !IsRectEmpty(&strip)) ready = upload_layer(strip_, strip, pixels, stride, changed);
  // The graph overlaps video. Never copy it into a retained clean
  // picture or stretch the existing strip to make room. Removal joins
  // the same commit as the restored tooltip and unchanged controls.
  if (ready) {
    if (wave && !IsRectEmpty(&wave->area)) {
      ready = upload_layer(wave_, wave->area, wave->pixels, wave->width * 4, changed);
    } else if (wave_.visual) {
      ready = close_layer(wave_);
      changed = true;
    }
  }
  if (ready) {
    if (hint && !IsRectEmpty(&hint->area)) {
      ready = upload_layer(hint_, hint->area, hint->pixels, hint->width * 4, changed);
    } else if (hint_.visual) {
      ready = close_layer(hint_);
      changed = true;
    }
  }
  if (ready && !changed) return true;
  if (ready && SUCCEEDED(strip_device_->GetDeviceRemovedReason()) &&
      SUCCEEDED(composition_->Commit())) return true;
  // Preserve the ID and generation of any successful video flip.
  // Restore GDI controls, or let the next layout or blocked-latency
  // check recover the tree if the visual cannot be detached.
  if (!close_layer(hint_) || !close_layer(wave_) || !close_layer(strip_) || FAILED(composition_->Commit()))
    composition_lost_ = true;
  strip_device_.Reset();
  InvalidateRect(target, nullptr, FALSE);
  return false;
}

bool flip_presenter::bind_composition(HWND window, IDXGIFactory2* factory,
                                      DXGI_SWAP_CHAIN_DESC1 descriptor, RECT picture) {
  static const HMODULE dcomp = LoadLibraryExW(L"dcomp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  MS_TRACE(START_COMPOSITION_LOADED, dcomp != nullptr, 0, 0, 0);
  const auto create = dcomp ? reinterpret_cast<decltype(&DCompositionCreateDevice2)>(
      GetProcAddress(dcomp, "DCompositionCreateDevice2")) : nullptr;
  // Use an alpha-composited layer. Switching between independent scanout
  // and desktop composition during a gesture can hold a flip for a refresh.
  descriptor.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
  descriptor.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
  descriptor.Width = picture.right - picture.left;
  descriptor.Height = picture.bottom - picture.top;
  ComPtr<IDXGISwapChain1> chain;
  if (create && SUCCEEDED(create(nullptr, IID_PPV_ARGS(&composition_))) &&
      SUCCEEDED(factory->CreateSwapChainForComposition(queue_.Get(), &descriptor, nullptr, &chain)) &&
      SUCCEEDED(chain.As(&swap_chain_)) &&
      SUCCEEDED(composition_->CreateTargetForHwnd(window, TRUE, &target_)) &&
      SUCCEEDED(composition_->CreateVisual(&visual_)) &&
      SUCCEEDED(visual_->SetContent(swap_chain_.Get())) &&
      SUCCEEDED(visual_->SetBorderMode(DCOMPOSITION_BORDER_MODE_HARD)) &&
      SUCCEEDED(composition_->CreateVisual(&root_)) &&
      SUCCEEDED(root_->AddVisual(visual_.Get(), TRUE, nullptr)) &&
      SUCCEEDED(target_->SetRoot(root_.Get())) && place(picture)) return true;
  root_.Reset();
  visual_.Reset();
  target_.Reset();
  composition_.Reset();
  swap_chain_.Reset();
  return false;
}

bool flip_presenter::bind_window(HWND window, UINT width, UINT height, bool uncapped, bool moving,
                                 const RECT* picture, bool hdr_source) {
  ComPtr<IDXGIFactory2> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
  factory_ = factory;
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
  descriptor.Format = format_;
  descriptor.SampleDesc.Count = 1;
  descriptor.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  descriptor.BufferCount = buffer_count;
  // Every new surface is already CPU-scaled to the exact client size.
  // While a resize is ahead of the next flip, preserve the complete
  // previous client instead of cropping or smearing its right/bottom edges.
  descriptor.Scaling = DXGI_SCALING_STRETCH;
  descriptor.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  descriptor.Flags = flags_;
  // An HDR source on an SDR output uses the ordinary tone-mapped SDR
  // picture. Reserve the native chain for an actual HDR10 output.
  if (picture && !uncapped && (!hdr_source || !hdr_enabled(window)) &&
      bind_composition(window, factory.Get(), descriptor, *picture)) {
    width = picture->right - picture->left;
    height = picture->bottom - picture->top;
  } else {
    strip_device_.Reset();
    ComPtr<IDXGISwapChain1> swap_chain;
    if (FAILED(factory->CreateSwapChainForHwnd(queue_.Get(), window, &descriptor,
                                               nullptr, nullptr, &swap_chain)) ||
        FAILED(swap_chain.As(&swap_chain_))) return false;
  }
  if (FAILED(set_moving(moving))) return false;
  factory->MakeWindowAssociation(window, DXGI_MWA_NO_WINDOW_CHANGES);
  ready_ = swap_chain_->GetFrameLatencyWaitableObject();
  if (!ready_) return false;
  UINT support = 0;
  const auto sdr = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
  if (SUCCEEDED(swap_chain_->CheckColorSpaceSupport(sdr, &support)) &&
      (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)) swap_chain_->SetColorSpace1(sdr);
  if (!get_back_buffers(width, height) || !prepare_upload(width, height)) return false;
  if (composed()) set_resizing(window);
  return true;
}

// Output descriptions belong to the factory that enumerated them. Windows
// invalidates it on an Advanced Color change, even without a monitor move.
bool flip_presenter::stale_output() {
  if (!monitor_ || GetTickCount64() < next_check_) return false;
  next_check_ = GetTickCount64() + 500;
  if (factory_ && factory_->IsCurrent()) return false;
  invalidate_display();
  return true;
}

bool flip_presenter::hdr_enabled(HWND window) {
#ifdef VP9_RENDER_TEST
  if (simulate_hdr) return true;
  if (simulate_sdr) return false;
#endif
  stale_output();
  HMONITOR current = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
  if (current && monitor_ == current) return hdr_enabled_;
  monitor_ = current;
  refresh_signal_ = true;
  hdr_enabled_ = false;
  if (!current) return false;
  if (!factory_ || !factory_->IsCurrent()) {
    factory_.Reset();
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory_)))) return false;
  }
  for (UINT a = 0; ; ++a) {
    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(factory_->EnumAdapters1(a, &adapter))) break;
    for (UINT n = 0; ; ++n) {
      ComPtr<IDXGIOutput> out;
      if (FAILED(adapter->EnumOutputs(n, &out))) break;
      ComPtr<IDXGIOutput6> modern;
      DXGI_OUTPUT_DESC1 desc{};
      if (SUCCEEDED(out.As(&modern)) && SUCCEEDED(modern->GetDesc1(&desc)) &&
          desc.AttachedToDesktop && desc.Monitor == current) {
        hdr_enabled_ = desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        return hdr_enabled_;
      }
    }
  }
  return false;
}

static DXGI_HDR_METADATA_HDR10 hdr10_metadata(const vp9_play_frame& frame) {
  // BT.2020/D65, 1000 nits, 0.005 nit black. HLG uses the reference
  // display in the Wuffs conversion, regardless of input mastering data.
  DXGI_HDR_METADATA_HDR10 result = {{35400, 14600}, {8500, 39850}, {6550, 2300},
                                   {15635, 16450}, 1000, 50, 0, 0};
  if (frame.transfer == 18) return result;
  const auto& m = frame.hdr;
  // Reject impossible xy points as a set. A corrupt metadata field must
  // not replace a valid D65 default with an out-of-range value.
  auto valid_xy = [](UINT16 x, UINT16 y) {
    return x && y && static_cast<UINT>(x) + y <= 50000;
  };
  if (m.has_primaries && valid_xy(m.white_x, m.white_y) &&
      valid_xy(m.primary_x[0], m.primary_y[0]) && valid_xy(m.primary_x[1], m.primary_y[1]) &&
      valid_xy(m.primary_x[2], m.primary_y[2])) {
    UINT16* xy[] = {result.RedPrimary, result.GreenPrimary, result.BluePrimary};
    for (unsigned i = 0; i < 3; ++i) {
      xy[i][0] = m.primary_x[i];
      xy[i][1] = m.primary_y[i];
    }
    result.WhitePoint[0] = m.white_x;
    result.WhitePoint[1] = m.white_y;
  }
  // DXGI's max is in whole nits. Its minimum uses units of 0.0001 nit.
  if (m.has_luminance && m.max_luminance >= 10000 &&
      m.max_luminance <= 100000000 && m.min_luminance < m.max_luminance) {
    UINT peak = (m.max_luminance + 5000) / 10000;
    if (m.min_luminance < peak * 10000) {
      result.MaxMasteringLuminance = peak;
      result.MinMasteringLuminance = m.min_luminance;
    }
  }
  if (m.has_light) {
    result.MaxContentLightLevel = m.max_cll;
    result.MaxFrameAverageLightLevel = m.max_fall;
  }
  return result;
}

bool flip_presenter::set_output(const vp9_play_frame* frame, UINT width, UINT height) {
  const bool want = frame != nullptr;
  const bool resize = want != hdr10() || (want && (width != width_ || height != height_));
  if (resize || (want && refresh_signal_)) {
    // All uses are between ready() and the next submission. In particular
    // there must be no pending copy when releasing the previous buffers.
    if (FAILED(error_) || fence_->GetCompletedValue() != fence_value_) return false;
    format_ = want ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
    if (resize && (!get_back_buffers(width, height) || !prepare_upload(width, height))) return false;
    // A monitor change can preserve size and pixel format while changing
    // color space support. Revalidate and re-send the metadata there too.
    auto space = want ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 :
                        DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
#ifdef VP9_RENDER_TEST
    // Exercise R10 copies on an SDR desktop without labeling them PQ.
    if (want && reject_hdr) return false;
    if (simulate_hdr) space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
#endif
    UINT support = 0;
    if (FAILED(swap_chain_->CheckColorSpaceSupport(space, &support)) ||
        !(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) ||
        FAILED(swap_chain_->SetColorSpace1(space))) return false;
    if (!want && have_metadata_) {
      ComPtr<IDXGISwapChain4> chain;
      if (SUCCEEDED(swap_chain_.As(&chain))) chain->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_NONE, 0, nullptr);
    }
    have_metadata_ = false;
    refresh_signal_ = false;
  }
  if (want) {
    auto md = hdr10_metadata(*frame);
    if (!have_metadata_ || memcmp(&md, &metadata_, sizeof md)) {
      // Advisory only. Windows may ignore static metadata. The mandatory
      // PQ transfer and BT.2020 primaries are signaled via SetColorSpace1.
      ComPtr<IDXGISwapChain4> chain;
#ifdef VP9_RENDER_TEST
      if (!simulate_hdr)
#endif
      if (SUCCEEDED(swap_chain_.As(&chain)))
        chain->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof md, &md);
      metadata_ = md;
      have_metadata_ = true;
    }
  }
  return true;
}

void flip_presenter::set_resizing(HWND window) {
  if (!window) {
    // Composition can also resize on maximize, restore and style changes.
    // Keep the reservation through those transitions to retain feedback.
    if (composed()) return;
    reserve_width_ = reserve_height_ = 0;
    return;
  }
  if (reserve_width_ || declined_crop_) return;
  MONITORINFO m{};
  m.cbSize = sizeof m;
  if (GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &m)) {
    // At most 42.2 MiB of raw pixels across the three reserved surfaces.
    reserve_width_ = min(2560L, m.rcMonitor.right - m.rcMonitor.left);
    reserve_height_ = min(1440L, m.rcMonitor.bottom - m.rcMonitor.top);
  }
}

bool flip_presenter::resize_buffers(UINT width, UINT height) {
  if (width_ || height_) {
    for (auto& buffer : back_buffers_) buffer.Reset();
    if (FAILED(swap_chain_->ResizeBuffers(buffer_count, width, height, format_, flags_))) return false;
#ifdef VP9_RENDER_TEST
    ++resize_count;
#endif
  }
  for (UINT i = 0; i < buffer_count; ++i) {
    if (FAILED(swap_chain_->GetBuffer(i, IID_PPV_ARGS(&back_buffers_[i])))) return false;
  }
  return true;
}

bool flip_presenter::crop_buffers(UINT width, UINT height) {
  // Only for an existing SDR chain with a reservation. Keep format
  // changes and HDR on the ordinary exact-sized allocation path.
  if (!width_ || !height_ || declined_crop_ || width > reserve_width_ ||
      height > reserve_height_ || hdr10()) return false;
  auto desc = back_buffers_[0]->GetDesc();
  if (desc.Format != format_) return false;
  bool fits = desc.Width == reserve_width_ && desc.Height == reserve_height_;
  if (!fits) fits = resize_buffers(reserve_width_, reserve_height_);
#ifdef VP9_RENDER_TEST
  if (reject_crop) fits = false;
#endif
  UINT w = 0, h = 0;
  if (fits && SUCCEEDED(swap_chain_->SetSourceSize(width, height)) &&
      SUCCEEDED(swap_chain_->GetSourceSize(&w, &h)) && w == width && h == height) return true;
  declined_crop_ = true;
  return false;
}

bool flip_presenter::get_back_buffers(UINT width, UINT height) {
  // A resize invalidates DXGI frame statistics. Reuse the same buffers
  // during the gesture so that the display clock keeps receiving feedback.
  // An unsupported crop or a failed large allocation retries at exact size.
  const bool reserved = crop_buffers(width, height);
  if (!reserved && !resize_buffers(width, height)) return false;
  if (composed()) {
    // DXGI first stretches the active source crop to the full buffer.
    // Normalize that extent, including when a larger surface is reused.
    auto extent = back_buffers_[0]->GetDesc();
    DXGI_MATRIX_3X2_F m{};
    m._11 = local_extent / static_cast<float>(extent.Width);
    m._22 = local_extent / static_cast<float>(extent.Height);
    if (FAILED(swap_chain_->SetMatrixTransform(&m))) return false;
  }
  cropped_ = reserved && (width != reserve_width_ || height != reserve_height_);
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
#ifdef VP9_RENDER_TEST
  if (simulate_composition_loss) return false;
#endif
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
  const bool resized = width != width_ || height != height_ || (cropped_ && !reserve_width_);
  if (resized && !prepare_upload(width, height)) return E_FAIL;
  HRESULT hr = commands_->Reset();
  if (FAILED(hr)) return hr;
  hr = copy_->Reset(commands_.Get(), nullptr);
  if (FAILED(hr)) return hr;

  const size_t row_bytes = static_cast<size_t>(width) * 4;
  BYTE* destination = mapped_ + layout_.Offset;
  if (composed() && !hdr10()) {
    // GDI may leave the high byte zero. Write opaque premultiplied BGRA
    // while copying, without reading the write-combined upload buffer.
    for (UINT y = 0; y < height; ++y) {
      auto* dst = reinterpret_cast<uint32_t*>(
          destination + static_cast<size_t>(y) * layout_.Footprint.RowPitch);
      auto* src = reinterpret_cast<const uint32_t*>(pixels + static_cast<size_t>(y) * stride);
      for (UINT x = 0; x < width; ++x) dst[x] = src[x] | 0xFF000000;
    }
  } else if (layout_.Footprint.RowPitch == row_bytes && stride == row_bytes) {
    memcpy(destination, pixels, static_cast<size_t>(stride) * height);
  } else {
    for (UINT row = 0; row < height; ++row) {
      memcpy(destination + row * static_cast<size_t>(layout_.Footprint.RowPitch),
             pixels + row * static_cast<size_t>(stride), row_bytes);
    }
  }
  // Keep the previous presented surface available while preparing the complete
  // replacement image. The upload covers exactly the presented region.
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
  if (cropped_ && composed() && width && height) {
    // During a resize DWM can magnify the old picture before the next
    // flip. Bilinear taps then reach one texel past the active crop into
    // the larger SDR buffer. Extend the edges from the same upload.
    // crop_buffers verified the reservation and source dimensions.
    if (width < reserve_width_) {
      D3D12_BOX right{width - 1, 0, 0, width, height, 1};
      copy_->CopyTextureRegion(&output, width, 0, 0, &input, &right);
    }
    if (height < reserve_height_) {
      D3D12_BOX bottom{0, height - 1, 0, width, height, 1};
      copy_->CopyTextureRegion(&output, 0, height, 0, &input, &bottom);
    }
    if (width < reserve_width_ && height < reserve_height_) {
      D3D12_BOX corner{width - 1, height - 1, 0, width, height, 1};
      copy_->CopyTextureRegion(&output, width, height, 0, &input, &corner);
    }
  }
  barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
#ifdef VP9_RENDER_TEST
  if (capture) {
    // The test reads the actual back buffer before flip-discard Present.
    auto desc = upload_->GetDesc();
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    captured.Reset();
    hr = device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&captured));
    if (FAILED(hr)) return hr;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    copy_->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION read = input;
    read.pResource = captured.Get();
    D3D12_BOX active{0, 0, 0, width, height, 1};
    copy_->CopyTextureRegion(&read, 0, 0, 0, &output, &active);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
  }
#endif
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
  const bool priming = !prerolled();
  LARGE_INTEGER entering{};
  if (priming && composed()) QueryPerformanceCounter(&entering);
  const int64_t prior = present_return_.QuadPart;
  hr = swap_chain_->Present(uncapped_ ? 0 : 1, present_flags);
  if (hr == S_OK) {
    // Queue observations must exclude the time spent updating controls.
    QueryPerformanceCounter(&present_return_);
    slot_ = false;
    if (priming) ++preroll_submissions_;
    UINT count = 0;
    if ((id || priming) && SUCCEEDED(swap_chain_->GetLastPresentCount(&count))) {
      if (id) *id = count;
      if (priming) {
        prior_return_ = count - last_preroll_submission_ == 1 ? prior : 0;
        latest_call_ = entering.QuadPart;
        last_preroll_submission_ = count;
      }
    } else if (priming) {
      confirmed_sync_ = latest_call_ = 0;
    }
  }
  return hr;
}

#ifdef VP9_RENDER_TEST
bool flip_presenter::readback(uint32_t* pixels) {
  if (!captured || FAILED(fence_->SetEventOnCompletion(fence_value_, completed_)) ||
      WaitForSingleObject(completed_, 5000) != WAIT_OBJECT_0) return false;
  void* mapped = nullptr;
  if (FAILED(captured->Map(0, nullptr, &mapped))) return false;
  for (UINT y = 0; y < height_; ++y)
    memcpy(pixels + static_cast<size_t>(y) * width_, static_cast<BYTE*>(mapped) + layout_.Offset +
            static_cast<size_t>(y) * layout_.Footprint.RowPitch, width_ * 4);
  D3D12_RANGE no_write{0, 0};
  captured->Unmap(0, &no_write);
  return true;
}
#endif

bool flip_presenter::prerolled() const {
  // Look for regular refresh feedback, with a bound on outputs where it is
  // sparse. Ordinary playback needs the same startup check at either depth.
  return uncapped_ || consecutive_flips_ >= 4 || preroll_submissions_ >= 12;
}

bool flip_presenter::statistics(vp9_present_statistics* stats) {
  DXGI_FRAME_STATISTICS sample{};
  const HRESULT hr = swap_chain_->GetFrameStatistics(&sample);
  stats->disjoint = FAILED(hr);
  if (FAILED(hr) || !sample.PresentCount || sample.PresentCount == last_statistics_ ||
      !sample.SyncQPCTime.QuadPart) {
    if (ms_trace_enabled()) {
      if (FAILED(hr)) {
        if (!failed_polls_) MS_TRACE(DXGI_STATS_ERROR, hr, last_statistics_, stale_polls_, 0);
        if (failed_polls_ != UINT_MAX) ++failed_polls_;
      } else if (stale_polls_ != UINT_MAX) {
        ++stale_polls_;
      }
    }
    return false;
  }
  if (ms_trace_enabled()) {
    // Missing IDs are observation gaps, not evidence that a flip was
    // dropped. Report the unfiltered interval, even during sparse tests.
    if (sample.PresentCount - last_statistics_ != 1 || failed_polls_)
      MS_TRACE(DXGI_STATS_GAP, last_statistics_, sample.PresentCount, stale_polls_, failed_polls_);
    stale_polls_ = failed_polls_ = 0;
  }
  if (!prerolled()) {
    const UINT raw = last_preroll_submission_ - sample.PresentCount;
    const UINT presents = sample.PresentCount - last_statistics_;
    const UINT refreshes = sample.PresentRefreshCount - previous_refresh_;
    // SyncQPCTime dates the presented frame only when both counters agree.
    // Count depth at that refresh. Never infer a missing frame or count a
    // call which had already started but might have straddled the vblank.
    const int64_t sync = sample.PresentRefreshCount == sample.SyncRefreshCount ?
        sample.SyncQPCTime.QuadPart : 0;
    UINT lag = raw;
    if (raw == 2 && confirmed_sync_ && sync) {
      LARGE_INTEGER now{};
      QueryPerformanceCounter(&now);
      if (vp9_preroll_late_report(raw, presents, refreshes, confirmed_sync_, prior_return_,
                                  sync, latest_call_, now.QuadPart)) lag = 1;
    }
    confirmed_sync_ = lag == 1 && latest_call_ > 0 &&
        (raw == 2 || (latest_call_ < present_return_.QuadPart &&
                      present_return_.QuadPart < sync)) ? sync : 0;
    consecutive_flips_ = vp9_preroll_streak(consecutive_flips_, lag, previous_lag_, presents, refreshes);
    MS_TRACE(DISPLAY_PREROLL, sample.PresentCount, raw, lag, consecutive_flips_);
    previous_lag_ = lag;
    previous_refresh_ = sample.PresentRefreshCount;
  }
  last_statistics_ = sample.PresentCount;
  *stats = {sample.PresentCount, sample.PresentRefreshCount, sample.SyncRefreshCount,
            sample.SyncQPCTime.QuadPart, 0, false};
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
  uint64_t started;
  flip_presenter* presenter;
  bool with_strip;
};

struct vp9_renderer {
  ULONG_PTR token;
  HDC memory;
  HBITMAP buffer;
  HGDIOBJ original;
  BYTE* pixels;
  int width;
  int height;
  RECT picture, strip;
  UINT canvas_width;
  UINT canvas_height;
  bilinear_scaler scaler;
  flip_presenter* flip;
  flip_preparation* preparation;
  flip_preparation* retirement;
  uint64_t retry_at;  // 0 allows first open. UINT64_MAX waits for a display change.
  uint32_t swap_chain_generation;
  bool force_gdi;
  bool uncapped;
  bool moving;
  bool used_device_retry;
  uint32_t* pq;
  size_t pq_capacity;
  bool hdr_pending, hdr_frame, clean_picture;
  control_bitmap overlay, hint, wave;
  HDC panel_dc;
  bool controls_live, controls_baked;
};

static void release_control_bitmap(control_bitmap& b) {
  if (b.original) SelectObject(b.dc, b.original);
  if (b.buffer) DeleteObject(b.buffer);
  if (b.dc) DeleteDC(b.dc);
  b = {};
}

// Keep client coordinates even when the backing DIB holds only a small
// rectangle. Horizontal movement normally changes the origin alone.
static HDC control_canvas(control_bitmap& b, HDC source, RECT box) {
  if (box.left < 0 || box.top < 0 || IsRectEmpty(&box)) return nullptr;
  const UINT width = box.right - box.left, height = box.bottom - box.top;
  if (width > 32768 || height > 2048) return nullptr;
  if (!b.dc) b.dc = CreateCompatibleDC(source);
  if (!b.dc) return nullptr;
  if (width > b.width || height > b.height) {
    UINT w = (width + 63) & ~63U;
    UINT h = (height + 15) & ~15U;
    if (static_cast<uint64_t>(w) * h > 8 * 1024 * 1024) return nullptr;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = static_cast<LONG>(w);
    info.bmiHeader.biHeight = -static_cast<LONG>(h);
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP buffer = CreateDIBSection(source, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!buffer) return nullptr;
    HGDIOBJ old = SelectObject(b.dc, buffer);
    if (!old || old == HGDI_ERROR) {
      DeleteObject(buffer);
      return nullptr;
    }
    if (b.buffer) DeleteObject(b.buffer);
    else b.original = old;
    b.buffer = buffer;
    b.pixels = static_cast<BYTE*>(bits);
    b.width = w;
    b.height = h;
  }
  if (!SetViewportOrgEx(b.dc, -box.left, -box.top, nullptr)) return nullptr;
  b.area = box;
  return b.dc;
}

static constexpr uint64_t device_retry_delay_ms = 1000;

static flip_presenter* prepare_flip(bool with_strip) {
  flip_presenter* presenter = nullptr;
  try {
    presenter = new flip_presenter;
    if (presenter->prepare_device(with_strip)) return presenter;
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
  // Both GPU setup and final device release can take several refreshes.
  // No worker holds a window or a pointer to the renderer.
  if (work->presenter) {
    delete work->presenter;
    work->presenter = nullptr;
  } else {
    work->presenter = prepare_flip(work->with_strip);
    MS_TRACE(START_PREPARED, work->with_strip, work->presenter != nullptr, 0, 0);
  }
  InterlockedExchange(&work->ready, 1);
  release_preparation(work);
  return 0;
}

static bool start_device_work(flip_preparation** slot, flip_presenter* retiring, bool with_strip = false) {
  auto* work = static_cast<flip_preparation*>(calloc(1, sizeof(flip_preparation)));
  if (!work) return false;
  work->references = 2;
  work->started = GetTickCount64();
  work->presenter = retiring;
  work->with_strip = with_strip;
  if (!QueueUserWorkItem(prepare_replacement, work, WT_EXECUTELONGFUNCTION)) {
    free(work);
    return false;
  }
  *slot = work;
  return true;
}

static bool start_preparation(vp9_renderer* renderer) {
  // D3D12 devices are singletons per adapter. A still-live removed
  // device can make its replacement fail. retry_due waits for retirement.
  release_preparation(renderer->retirement);
  renderer->retirement = nullptr;
  return start_device_work(&renderer->preparation, nullptr, !renderer->uncapped);
}

static void release_flip(struct vp9_renderer* renderer) {
  release_preparation(renderer->preparation);
  renderer->preparation = nullptr;
  delete renderer->flip;
  renderer->flip = nullptr;
}

static void stop_flip(struct vp9_renderer* renderer, bool device_lost) {
  if (device_lost && renderer->flip && renderer->flip->detach_window() &&
      start_device_work(&renderer->retirement, renderer->flip)) {
    renderer->flip = nullptr;
  }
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
  MS_TRACE(START_GDIPLUS, 0, 0, 0, 0);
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
  release_control_bitmap(renderer->overlay);
  release_control_bitmap(renderer->hint);
  release_control_bitmap(renderer->wave);
  free(renderer->pq);
  release_scaler(&renderer->scaler);
  release_flip(renderer);
  release_preparation(renderer->retirement);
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

void vp9_renderer_set_resizing(struct vp9_renderer* renderer, HWND window) {
  if (renderer && renderer->flip) renderer->flip->set_resizing(window);
}

void vp9_renderer_display_changed(struct vp9_renderer* renderer) {
  if (!renderer || renderer->force_gdi) return;
  if (!renderer->flip && !renderer->preparation && !renderer->retry_at) return;
  renderer->used_device_retry = false;
  if (renderer->flip) renderer->flip->invalidate_display();
  if (!renderer->flip) {
    release_flip(renderer);
    renderer->retry_at = GetTickCount64();
  }
}

bool vp9_renderer_retry_due(const struct vp9_renderer* renderer) {
  if (renderer && renderer->flip) return renderer->flip->stale_output();
  return renderer && !renderer->force_gdi && renderer->retry_at &&
         (!renderer->retirement || InterlockedCompareExchange(&renderer->retirement->ready, 0, 0)) &&
         GetTickCount64() >= renderer->retry_at && (!renderer->preparation ||
         InterlockedCompareExchange(&renderer->preparation->ready, 0, 0));
}

int64_t vp9_renderer_present_qpc(const struct vp9_renderer* renderer) {
  return renderer && renderer->flip ? renderer->flip->present_qpc() : 0;
}

uint32_t vp9_renderer_swap_chain_generation(const struct vp9_renderer* renderer) {
  return vp9_renderer_is_d3d12(renderer) ? renderer->swap_chain_generation : 0;
}

bool vp9_renderer_is_d3d12(const struct vp9_renderer* renderer) {
  return renderer && renderer->flip;
}

bool vp9_renderer_is_composed(const struct vp9_renderer* r) {
  return r && r->flip && r->flip->composed();
}

bool vp9_renderer_layout(struct vp9_renderer* r, RECT picture) {
  return vp9_renderer_layout_controls(r, picture, {});
}

bool vp9_renderer_controls_composed(const struct vp9_renderer* r) {
  return vp9_renderer_is_composed(r) && r->flip->has_strip() && !IsRectEmpty(&r->strip);
}

// Only an already presented, clean picture may receive independent updates.
// In particular, never drag a second tip over one baked into the first frame
// while the device started up. No swap-chain calls or decoder work here.
HDC vp9_renderer_control_canvas(vp9_renderer* r, HDC video, RECT client, RECT panel,
                                bool fullscreen) {
  if (!r || (video && video != r->memory)) return nullptr;
  if (video) r->controls_baked = true;
  if ((!video && !r->controls_live) || !vp9_renderer_is_composed(r) || !r->flip->can_update() ||
      r->uncapped || r->force_gdi || r->hdr_frame || !r->memory || !r->pixels ||
      client.left || client.top || client.right != r->width || client.bottom != r->height ||
      fullscreen != !!IsRectEmpty(&r->strip) || (!fullscreen && !EqualRect(&panel, &r->strip)))
    return nullptr;
  r->overlay.area = r->hint.area = r->wave.area = {};
  HDC dc = r->memory;
  if (fullscreen && !IsRectEmpty(&panel)) {
    if (panel.top < 0 || panel.left || panel.right != client.right || panel.bottom != client.bottom)
      return nullptr;
    dc = control_canvas(r->overlay, r->memory, panel);
    if (!dc) return nullptr;
  }
  r->panel_dc = dc;
  r->controls_baked = false;
  return dc;
}

HDC vp9_renderer_hint_canvas(vp9_renderer* r, HDC panel, RECT hint) {
  if (!r || panel != r->panel_dc || r->controls_baked) return nullptr;
  if (hint.right > r->width || hint.bottom > r->height) return nullptr;
  HDC dc = control_canvas(r->hint, panel, hint);
  if (!dc) r->controls_baked = true;
  return dc;
}

static bool blend_wave(HDC target, const control_bitmap& source) {
  const RECT a = source.area;
  const int width = a.right - a.left, height = a.bottom - a.top;
  // Both DCs use client coordinates. The source viewport may have a
  // nonzero origin, including when a reused allocation is wider.
  return GdiAlphaBlend(target, a.left, a.top, width, height, source.dc, a.left, a.top,
                       width, height, {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA}) != FALSE;
}

bool vp9_renderer_wave(vp9_renderer* r, HDC panel, RECT box, const uint32_t* bgra,
                       unsigned stride_pixels) {
  if (!panel || !bgra || box.left < 0 || box.top < 0 || IsRectEmpty(&box) ||
      box.right > 32768 || box.bottom > 32768 || stride_pixels > 32768) return false;
  const UINT width = box.right - box.left, height = box.bottom - box.top;
  if (width > stride_pixels || height > 2048) return false;
  bool detached = r && r->panel_dc == panel && !r->controls_baked &&
                  vp9_renderer_is_composed(r);
  if (detached && (box.right > r->width || box.bottom > r->height)) return false;
  control_bitmap transient{};
  control_bitmap& image = r ? r->wave : transient;
  image.area = {};
  const bool ready = control_canvas(image, panel, box) != nullptr;
  bool drawn = false;
  if (ready) {
    for (UINT y = 0; y < height; ++y)
      memcpy(image.pixels + static_cast<size_t>(y) * image.width * 4,
             bgra + static_cast<size_t>(y) * stride_pixels, width * 4);
    // The existing HDR overlay pass accepts premultiplied GDI pixels.
    // Flush before reusing or retiring a source DIB read by GDI.
    drawn = detached || (blend_wave(panel, image) && GdiFlush());
    if (!detached) image.area = {};
  }
  if (!r) release_control_bitmap(transient);
  return drawn;
}

static bool submit_controls(vp9_renderer* r, HWND target) {
  if (!IsRectEmpty(&r->overlay.area))
    return r->flip->paint_strip(target, r->overlay.area, r->overlay.pixels, r->overlay.width * 4,
                                &r->hint, &r->wave);
  UINT pitch = r->canvas_width * 4;
  const BYTE* panel = IsRectEmpty(&r->strip) ? nullptr :
      r->pixels + static_cast<size_t>(r->strip.top) * pitch;
  return r->flip->paint_strip(target, r->strip, panel, pitch, &r->hint, &r->wave);
}

bool vp9_renderer_update_controls(vp9_renderer* r, HWND target) {
  if (!r || !r->controls_live || !r->panel_dc || r->controls_baked ||
      !vp9_renderer_is_composed(r) || !GdiFlush()) return false;
  return submit_controls(r, target);
}

bool vp9_renderer_layout_controls(struct vp9_renderer* r, RECT picture, RECT strip) {
  return vp9_renderer_restore_controls(r, nullptr, picture, strip);
}

bool vp9_renderer_restore_controls(struct vp9_renderer* r, HWND target, RECT picture, RECT strip) {
  if (!r || r->force_gdi || r->uncapped || picture.left < 0 || picture.top < 0 ||
      IsRectEmpty(&picture)) return false;
  bool changed = !EqualRect(&r->picture, &picture) || !EqualRect(&r->strip, &strip);
  if (changed) r->controls_live = false;
  r->picture = picture;
  r->strip = strip;
  if (!vp9_renderer_is_composed(r)) return false;
  const bool valid = r->flip->composition_valid();
  if (target && (strip.left || strip.top < picture.bottom || strip.right != r->width ||
                 strip.bottom != r->height || IsRectEmpty(&strip) || !GdiFlush())) target = nullptr;
  if (!valid || (changed && !r->flip->place(picture, strip, target, r->pixels,
                                             r->canvas_width * 4))) {
    // A removal or Commit can fail after CheckDeviceState succeeds.
    // Retry a failed layout once, even if D3D12 itself remains healthy.
    stop_flip(r, true);
    return false;
  }
  return true;
}

static bool startup_pending(const vp9_renderer* renderer);

bool vp9_renderer_ready(struct vp9_renderer* renderer) {
  if (!vp9_renderer_is_d3d12(renderer)) {
    if (!startup_pending(renderer)) return true;
    // The initial media window stays hidden until its first paint can
    // finish. A stalled driver must not hide it indefinitely. The worker
    // has its own reference and no access to the window or renderer.
    if (GetTickCount64() - renderer->preparation->started < device_retry_delay_ms) return false;
    MS_TRACE(START_DEVICE_TIMEOUT, device_retry_delay_ms, 0, 0, 0);
    stop_flip(renderer, false);
    return true;
  }
  if (renderer->flip->ready()) return true;
  // A lost composition device can strand the latency signal before
  // WM_PAINT gets to layout. Allow the same single retry as D3D loss.
  if (!renderer->flip->composed() || renderer->flip->composition_valid()) return false;
  stop_flip(renderer, true);
  return true;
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
  renderer->overlay.area = renderer->hint.area = renderer->wave.area = {};
  renderer->panel_dc = nullptr;
  renderer->controls_baked = false;
  renderer->hdr_pending = renderer->hdr_frame = renderer->clean_picture = false;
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
  int x = 0;
#if defined(_M_X64) || defined(__x86_64__)
  // Two pixels at a time. (a << 8) + (b - a) * w is in [0,65280],
  // so computing it modulo 2^16 gives the complete unsigned Q8 sum.
  const __m128i zero = _mm_setzero_si128();
  for (; x + 1 < scaler->target_width; x += 2) {
    const axis_sample a = scaler->x[x], b = scaler->x[x + 1];
    auto expand = [&](int i, int j) {
      __m128i two = _mm_unpacklo_epi32(_mm_cvtsi32_si128(source[i]), _mm_cvtsi32_si128(source[j]));
      return _mm_unpacklo_epi8(two, zero);
    };
    __m128i first = expand(a.first, b.first);
    __m128i last = expand(a.last, b.last);
    __m128i weight = _mm_unpacklo_epi64(_mm_set1_epi16(static_cast<short>(a.weight)),
                                         _mm_set1_epi16(static_cast<short>(b.weight)));
    __m128i delta = _mm_mullo_epi16(_mm_sub_epi16(last, first), weight);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(target + x),
                     _mm_add_epi16(_mm_slli_epi16(first, 8), delta));
  }
#endif
  for (; x < scaler->target_width; ++x) {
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
  int x = 0;
#if defined(_M_X64) || defined(__x86_64__)
  // Pack unsigned Q8 components into signed multiply-add pairs by
  // subtracting 32768. The weights sum to 256, so restore 32768*256
  // and add the one rounding bias together, before shifting to bytes.
  const __m128i sign = _mm_set1_epi16(-32768);
  const __m128i weights = _mm_set1_epi32(static_cast<int>((weight << 16) | other));
  const __m128i bias = _mm_set1_epi32(32768 * 256 + 32768);
  auto pair_of_pixels = [&](int i) {
    __m128i a = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(first + i)), sign);
    __m128i b = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(last + i)), sign);
    auto channels = [&](const __m128i taps) {
      return _mm_srli_epi32(_mm_add_epi32(_mm_madd_epi16(taps, weights), bias), 16);
    };
    return _mm_packs_epi32(channels(_mm_unpacklo_epi16(a, b)), channels(_mm_unpackhi_epi16(a, b)));
  };
  for (; x + 3 < width; x += 4) {
    _mm_storeu_si128(reinterpret_cast<__m128i*>(target + x),
                     _mm_packus_epi16(pair_of_pixels(x), pair_of_pixels(x + 2)));
  }
#endif
  for (; x < width; ++x) {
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

bool vp9_scale_bgra(uint32_t* target, int tw, int th,
                    const uint32_t* source, int sw, int sh) {
  if (!target || !source || tw <= 0 || th <= 0 || sw <= 0 || sh <= 0 ||
      static_cast<size_t>(tw) > SIZE_MAX / 4 / th ||
      static_cast<size_t>(sw) > SIZE_MAX / 4 / sh ||
      tw > INT_MAX / 2 || static_cast<size_t>(tw) > SIZE_MAX / 16 ||
      static_cast<size_t>(th) > SIZE_MAX / sizeof(axis_sample)) return false;
  if (tw == sw && th == sh) {
    memcpy(target, source, static_cast<size_t>(tw) * th * 4);
    return true;
  }
  bilinear_scaler scaler{};
  if (!configure_scaler(&scaler, sw, sh, tw, th)) return false;
  scale_pixels(&scaler, target, tw, source);
  release_scaler(&scaler);
  return true;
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

// Full-range 10-bit PQ channels. Work per channel to retain the same
// center sampling, Q8 weights and single rounding as the SDR scaler.
static void scale_hdr10(const bilinear_scaler& s, uint32_t* target, int stride,
                        const uint32_t* source) {
  for (int y = 0; y < s.target_height; ++y) {
    auto v = s.y[y];
    auto top = source + static_cast<size_t>(v.first) * s.source_width;
    auto bottom = source + static_cast<size_t>(v.last) * s.source_width;
    for (int x = 0; x < s.target_width; ++x) {
      auto u = s.x[x];
      uint32_t p = 0xC0000000;
      for (unsigned shift = 0; shift < 30; shift += 10) {
        auto row = [&](const uint32_t* r) {
          return ((r[u.first] >> shift) & 1023) * (256 - u.weight) +
                 ((r[u.last] >> shift) & 1023) * u.weight;
        };
        uint32_t sum = row(top) * (256 - v.weight) + row(bottom) * v.weight;
        p |= ((sum + 32768) >> 16) << shift;
      }
      target[x] = p;
    }
    target += stride;
  }
}

// ST 2084 display luminance in cd/m². Tables are computed once, never
// per picture. BT.2408 graphics white is 203 cd/m².
struct overlay_light {
  double srgb[256], pq[1024], threshold[1023];
  static double luminance(double e) {
    double x = pow(e / 1023.0, 32.0 / 2523);
    return 10000 * pow(max(0.0, x - 3424.0 / 4096) /
                            (2413.0 / 128 - 2392.0 / 128 * x), 16384.0 / 2610);
  }
  overlay_light() {
    for (int i = 0; i < 256; ++i) {
      double e = i / 255.0;
      srgb[i] = 203 * (e <= 0.04045 ? e / 12.92 : pow((e + 0.055) / 1.055, 2.4));
    }
    for (int i = 0; i < 1024; ++i) pq[i] = luminance(i);
    for (int i = 0; i < 1023; ++i) threshold[i] = luminance(i + 0.5);
  }
  unsigned code(double light) const {
    unsigned lo = 0, hi = 1023;
    while (lo < hi) {
      unsigned m = (lo + hi) / 2;
      if (light >= threshold[m]) lo = m + 1;
      else hi = m;
    }
    return lo;
  }
};

static uint32_t blend_overlay(uint32_t background, uint32_t bgra) {
  if (!bgra) return background;
  static const overlay_light light;
  // GdiAlphaBlend produces premultiplied BGRA. GDI opaque text clears the
  // high byte, but has nonzero RGB (including its opaque gray backing).
  unsigned a = bgra >> 24;
  if (!a) a = 255;
  auto component = [&](unsigned shift) {
    unsigned v = (bgra >> shift) & 255;
    return light.srgb[min(255u, (v * 255 + a / 2) / a)];
  };
  double r = component(16), g = component(8), b = component(0);
  auto blend = [&](unsigned shift, double target) {
    double base = light.pq[(background >> shift) & 1023];
    return light.code(((255 - a) * base + a * target) / 255) << shift;
  };
  // Linear sRGB/BT.709 primaries to BT.2020 (D65), then composite in light.
  return 0xC0000000 |
         blend(0,  0.627404 * r + 0.329283 * g + 0.043313 * b) |
         blend(10, 0.069097 * r + 0.919540 * g + 0.011363 * b) |
         blend(20, 0.016391 * r + 0.088013 * g + 0.895596 * b);
}

void vp9_renderer_no_overlays(vp9_renderer* r) {
  if (r) r->clean_picture = true;
}

static void compose_hdr10(vp9_renderer* r) {
  // The control strip has long runs of flat, opaque GDI colors. Reuse
  // their PQ conversion only when the picture underneath cannot affect it.
  uint32_t previous = 0, converted = 0;
  for (int y = 0; y < r->height; ++y) {
    auto row = r->pq + static_cast<size_t>(y) * r->width;
    auto layer = reinterpret_cast<const uint32_t*>(r->pixels) +
                 static_cast<size_t>(y) * r->canvas_width;
    for (int x = 0; x < r->width; ++x) {
      uint32_t color = layer[x];
      if (!color) continue;
      if (color == previous) {
        row[x] = converted;
      } else {
        row[x] = blend_overlay(row[x], color);
        if (!(color >> 24) || (color >> 24) == 255) {
          previous = color;
          converted = row[x];
        }
      }
    }
  }
}

// Clear the active canvas outside the rectangle we are about to replace.
// On a full-size SDR draw that skips an entire extra frame-sized write.
// Rows can have padding left over from a larger window.
static void clear_matte(vp9_renderer* r, RECT box) {
  const size_t stride = r->canvas_width;
  const size_t right = r->width - box.right;
  auto row = reinterpret_cast<uint32_t*>(r->pixels);
  for (int y = 0; y < box.top; ++y, row += stride) memset(row, 0, r->width * 4ULL);
  if (box.left || right) {
    for (int y = box.top; y < box.bottom; ++y, row += stride) {
      if (box.left) memset(row, 0, box.left * 4ULL);
      if (right) memset(row + box.right, 0, right * 4);
    }
  } else {
    row += (box.bottom - box.top) * stride;
  }
  for (int y = box.bottom; y < r->height; ++y, row += stride) memset(row, 0, r->width * 4ULL);
}

void vp9_renderer_draw(struct vp9_renderer* renderer, HDC destination,
                       const BYTE* bgra, int width, int height, RECT box) {
  if (!destination || !bgra || width <= 0 || width > INT_MAX / 4 || height <= 0 ||
      box.right <= box.left || box.bottom <= box.top) return;
  const int tw = box.right - box.left, th = box.bottom - box.top;
  const bool same_size = tw == width && th == height;
  if (renderer && renderer->hdr_pending) {
    // hdr10() already validated the rectangle and reserved all storage.
    GdiFlush();
    clear_matte(renderer, {});  // HDR stores only overlays in the DIB.
    auto src = reinterpret_cast<const uint32_t*>(bgra);
    uint32_t* dest = renderer->pq + static_cast<size_t>(box.top) * renderer->width + box.left;
    if (same_size) {
      for (int y = 0; y < height; ++y) {
        memcpy(dest, src, static_cast<size_t>(width) * 4);
        dest += renderer->width;
        src += width;
      }
    } else {
      scale_hdr10(renderer->scaler, dest, renderer->width, src);
    }
    renderer->hdr_frame = true;
    return;
  }
  if (!renderer || destination != renderer->memory || !renderer->pixels) {
    draw_with_gdiplus(destination, bgra, width, height, box);
    return;
  }

  // Flush pending GDI operations on this DIB before writing its memory.
  GdiFlush();
  if (box.left < 0 || box.top < 0 || box.right > renderer->width ||
      box.bottom > renderer->height ||
      (!same_size && !configure_scaler(&renderer->scaler, width, height, tw, th))) {
    clear_matte(renderer, {});
    draw_with_gdiplus(destination, bgra, width, height, box);
    return;
  }
  clear_matte(renderer, box);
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
    MS_TRACE(START_PREPARE, renderer->uncapped, 0, 0, 0);
    // A worker allocation failure must not turn a first paint into
    // synchronous device creation on the window thread.
    if (!start_preparation(renderer)) stop_flip(renderer, false);
  }
}

static void open_flip(vp9_renderer* renderer, HWND target, bool hdr_source = false) {
  flip_presenter* presenter = nullptr;
  if (!renderer->retry_at) {
    auto* preparation = renderer->preparation;
    if (!preparation) {
      presenter = prepare_flip(!renderer->uncapped && !IsRectEmpty(&renderer->strip));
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
  const RECT* picture = IsRectEmpty(&renderer->picture) ? nullptr : &renderer->picture;
  MS_TRACE(START_BIND, renderer->width, renderer->height, hdr_source, presenter != nullptr);
  if (presenter && presenter->bind_window(target, renderer->width, renderer->height,
                                          renderer->uncapped, renderer->moving, picture, hdr_source)) {
    renderer->flip = presenter;
    renderer->retry_at = 0;
    ++renderer->swap_chain_generation;
  } else {
    delete presenter;
    stop_flip(renderer, false);
  }
  MS_TRACE(START_BOUND, renderer->flip != nullptr, vp9_renderer_is_composed(renderer),
           renderer->swap_chain_generation, 0);
}

bool vp9_renderer_hdr10(vp9_renderer* r, HWND target, const vp9_play_frame* f, RECT box) {
  if (!r || r->force_gdi || !r->pixels || !f || (f->transfer != 16 && f->transfer != 18) ||
      (f->primaries != 9 && f->primaries != 2) || !f->width || !f->height ||
      box.left < 0 || box.top < 0 || box.right > r->width || box.bottom > r->height ||
      box.left >= box.right || box.top >= box.bottom) return false;
  // Keep the entire HDR10 canvas, including the PQ overlays, together
  // on the native HWND chain. This also covers a move to an HDR display.
  if (!r->flip) open_flip(r, target, true);
  if (!r->flip || !r->flip->hdr_enabled(target)) return false;
  if (r->flip->composed()) {
    release_flip(r);
    open_flip(r, target, true);
    if (!r->flip || !r->flip->hdr_enabled(target)) return false;
  }
  UINT tw = box.right - box.left, th = box.bottom - box.top;
  if ((tw != f->width || th != f->height) &&
      !configure_scaler(&r->scaler, f->width, f->height, tw, th)) return false;
  const size_t count = static_cast<size_t>(r->width) * r->height;
  if (count > r->pq_capacity) {
    auto* p = static_cast<uint32_t*>(realloc(r->pq, count * 4));
    if (!p) return false;
    r->pq = p;
    r->pq_capacity = count;
  }
  if (!r->flip->set_output(f, r->width, r->height)) {
    stop_flip(r, r->flip->device_removed());
    return false;
  }
  // Letterbox pixels in the independent R10 layer are opaque black.
  // Never expose R10 pixels to GDI.
  if (tw != static_cast<UINT>(r->width) || th != static_cast<UINT>(r->height)) {
    for (size_t i = 0; i < count; ++i) r->pq[i] = 0xC0000000;
  }
  r->hdr_pending = true;
  return true;
}

enum vp9_render_result vp9_renderer_present(struct vp9_renderer* renderer,
    HWND target, HDC window, RECT dirty, bool has_picture, uint32_t* present_id) {
  if (present_id) *present_id = 0;
  if (!renderer->force_gdi) {
    if (!renderer->flip && has_picture) open_flip(renderer, target);
    if (renderer->flip) {
      GdiFlush();
      const bool hdr = renderer->hdr_frame;
      if (hdr && !renderer->clean_picture) compose_hdr10(renderer);
      const BYTE* pixels = hdr ? reinterpret_cast<BYTE*>(renderer->pq) : renderer->pixels;
      UINT stride = hdr ? static_cast<UINT>(renderer->width) : renderer->canvas_width;
      const bool composed = renderer->flip->composed();
      RECT box = composed ? renderer->picture : RECT{0, 0, renderer->width, renderer->height};
      if (box.left < 0 || box.top < 0 || box.right > renderer->width ||
          box.bottom > renderer->height || IsRectEmpty(&box)) return VP9_RENDER_BUSY;
      RECT strip = renderer->strip;
      if (composed && !IsRectEmpty(&strip) &&
          (strip.left || strip.top < box.bottom || strip.right != renderer->width ||
           strip.bottom != renderer->height)) return VP9_RENDER_BUSY;
      pixels += (static_cast<size_t>(box.top) * stride + box.left) * 4;
      UINT width = box.right - box.left, height = box.bottom - box.top;
      HRESULT hr = !hdr && !renderer->flip->set_output(nullptr, width, height) ? E_FAIL :
          renderer->flip->present(pixels, width, height, stride * 4, present_id);
      if (hr == S_OK) {
        // Do not advance the seek rail or status for a busy or occluded
        // picture. Keep the CPU controls within the same measured paint.
        renderer->controls_live = composed && submit_controls(renderer, target) &&
                                  !renderer->controls_baked;
        if (composed && (width != static_cast<UINT>(renderer->width) ||
                         height != static_cast<UINT>(renderer->height))) {
          // Keep the remaining matte, hints extending beyond the picture
          // and any GDI fallback controls on the parent.
          int saved = SaveDC(window);
          if (saved) {
            ExcludeClipRect(window, box.left, box.top, box.right, box.bottom);
            if (vp9_renderer_controls_composed(renderer))
              ExcludeClipRect(window, strip.left, strip.top, strip.right, strip.bottom);
            BitBlt(window, 0, 0, renderer->width, renderer->height, renderer->memory, 0, 0, SRCCOPY);
            RestoreDC(window, saved);
          }
        }
        return VP9_RENDER_D3D12;
      }
      if (hr == DXGI_ERROR_WAS_STILL_DRAWING || hr == DXGI_STATUS_OCCLUDED) return VP9_RENDER_BUSY;
      // The window can use GDI again once the flip chain has been released.
      const bool device_lost = hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
                               renderer->flip->device_removed();
      stop_flip(renderer, device_lost);
      InvalidateRect(target, nullptr, FALSE);
      // The HDR DIB contains only overlays. Repaint from native samples
      // via the SDR path after a failed HDR submit.
      if (hdr) return VP9_RENDER_BUSY;
      dirty = {0, 0, renderer->width, renderer->height};
    }
  }
  // A device can disappear between drawing and Present. Restore detached
  // controls to the CPU canvas before the fallback copies that canvas.
  if (!IsRectEmpty(&renderer->wave.area)) {
    blend_wave(renderer->memory, renderer->wave);
    GdiFlush();
    renderer->wave.area = {};
  }
  const control_bitmap* layers[] = {&renderer->overlay, &renderer->hint};
  for (const control_bitmap* b : layers) {
    RECT a = b->area;
    if (!IsRectEmpty(&a))
      BitBlt(renderer->memory, a.left, a.top, a.right - a.left, a.bottom - a.top,
             b->dc, a.left, a.top, SRCCOPY);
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
