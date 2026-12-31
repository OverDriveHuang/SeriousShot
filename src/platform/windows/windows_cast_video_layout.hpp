#pragma once

#include "platform/windows/windows_cast_video.hpp"
#include <dxgi.h>
#include <dcomp.h>
#include <d2d1.h>
#include <winrt/base.h>

namespace hdrshot::windows_cast::video_detail {

// The HWND is the viewport. Only its video child visual pans and zooms.
// All mutations and commits on this device belong to the render worker.
class VideoLayout {
 public:
  void open(HWND hwnd, QSize source, IDXGIDevice* device, IDXGISwapChain* chain) {
    hwnd_ = hwnd;
    source_ = source;
    winrt::check_hresult(DCompositionCreateDevice(device, IID_PPV_ARGS(composition_.put())));
    winrt::check_hresult(composition_->CreateTargetForHwnd(hwnd_, TRUE, target_.put()));
    winrt::check_hresult(composition_->CreateVisual(root_.put()));
    winrt::check_hresult(composition_->CreateVisual(backdrop_.put()));
    winrt::check_hresult(composition_->CreateVisual(video_.put()));
    make_backdrop();
    winrt::check_hresult(video_->SetContent(chain));
    winrt::check_hresult(video_->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR));
    // The swap chain must already be attached for the first Present. Keep
    // it under an opaque cover until both that Present and its layout qualify.
    winrt::check_hresult(root_->AddVisual(backdrop_.get(), TRUE, nullptr));
    winrt::check_hresult(root_->AddVisual(video_.get(), FALSE, backdrop_.get()));
    set_viewport(client_size());
    winrt::check_hresult(target_->SetRoot(root_.get()));
    winrt::check_hresult(composition_->Commit());
  }

  void detach() noexcept {
    if (target_ && SUCCEEDED(target_->SetRoot(nullptr)) && SUCCEEDED(composition_->Commit()))
      target_ = nullptr;
  }

  [[nodiscard]] QSize client_size() const {
    RECT bounds{};
    winrt::check_bool(GetClientRect(hwnd_, &bounds));
    return {int(bounds.right - bounds.left), int(bounds.bottom - bounds.top)};
  }

  void submitted() { submitted_ = true; }
  [[nodiscard]] CastViewLayout applied() const { return applied_; }

  void conceal() {
    submitted_ = false;
    applied_ = {};
    if (!front_) return;
    try {
      set_front(false);
      // Also overwrite a transform prepared by an admission that was lost.
      // No future commit can promote it along with new content.
      winrt::check_hresult(video_->SetTransform(D2D1::Matrix3x2F::Identity()));
      winrt::check_hresult(composition_->Commit());
    } catch (...) {
      // Covering failed. Try to remove the entire tree before decoder join;
      // teardown can retry a failed detach without committing stale changes.
      front_ = false;
      detach();
      throw;
    }
  }

  [[nodiscard]] CastViewLayout compose(const CastViewLayout& requested, const PresentationGate* gate) {
    if (!submitted_) return {};
    if (gate && !gate->valid()) {
      conceal();
      return {};
    }
    const auto viewport = client_size();
    if (viewport.isEmpty()) return {};
    const auto next = requested == CastViewLayout{} ? CastViewLayout::fit(source_, viewport)
                                                   : requested.for_viewport(viewport);
    if (!next.valid() || next.source != source_) return {};
    if (applied_.viewport == viewport && applied_.target == next.target) {
      // New revisions can resolve to the same snapped physical rectangle.
      applied_ = next;
      return applied_;
    }

    const auto prepare = [&] {
      const auto& r = next.target;
      const D2D_MATRIX_3X2_F matrix{float(r.width() / source_.width()), 0, 0,
                                    float(r.height() / source_.height()), float(r.x()), float(r.y())};
      set_viewport(viewport);
      winrt::check_hresult(video_->SetTransform(matrix));
      set_front(true);
    };
    const auto commit = [&] { winrt::check_hresult(composition_->Commit()); };
    if (!gate) {
      prepare();
      commit();
    } else if (!gate->draw_and_present(prepare, [&](PresentationGate::Admission admission) {
                 admission.unlock();
                 commit();
               })) {
      conceal();
      return {};
    }
    applied_ = next;
    return applied_;
  }

 private:
  void set_front(bool visible) {
    if (front_ == visible) return;
    winrt::check_hresult(root_->RemoveVisual(video_.get()));
    winrt::check_hresult(root_->AddVisual(video_.get(), visible ? TRUE : FALSE, backdrop_.get()));
    front_ = visible;
  }

  void set_viewport(QSize size) {
    // A minimized HWND can start at zero. Keep the hidden tree well formed
    // until its first nonempty physical viewport arrives.
    size = size.expandedTo(QSize(1, 1));
    const float w = float(size.width()), h = float(size.height());
    winrt::check_hresult(root_->SetClip(D2D1::RectF(0, 0, w, h)));
    winrt::check_hresult(backdrop_->SetTransform(D2D1::Matrix3x2F::Scale(w, h)));
  }

  void make_backdrop() {
    winrt::com_ptr<IDCompositionSurface> surface;
    winrt::check_hresult(composition_->CreateSurface(1, 1, DXGI_FORMAT_B8G8R8A8_UNORM,
                                                    DXGI_ALPHA_MODE_PREMULTIPLIED, surface.put()));
    winrt::com_ptr<ID2D1Factory> factory;
    winrt::check_hresult(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.put()));
    winrt::com_ptr<IDXGISurface> pixels;
    POINT offset{};
    winrt::check_hresult(surface->BeginDraw(nullptr, IID_PPV_ARGS(pixels.put()), &offset));
    try {
      winrt::com_ptr<ID2D1RenderTarget> paint;
      const auto properties = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
          D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
      winrt::check_hresult(factory->CreateDxgiSurfaceRenderTarget(pixels.get(), &properties, paint.put()));
      // DComp can allocate this pixel inside a larger shared texture.
      paint->BeginDraw();
      paint->PushAxisAlignedClip(D2D1::RectF(float(offset.x), float(offset.y),
                                            float(offset.x + 1), float(offset.y + 1)),
                                 D2D1_ANTIALIAS_MODE_ALIASED);
      paint->Clear(D2D1::ColorF(0x1b1b1bU));
      paint->PopAxisAlignedClip();
      winrt::check_hresult(paint->EndDraw());
    } catch (...) {
      surface->EndDraw();
      throw;
    }
    winrt::check_hresult(surface->EndDraw());
    winrt::check_hresult(backdrop_->SetContent(surface.get()));
    winrt::check_hresult(backdrop_->SetBorderMode(DCOMPOSITION_BORDER_MODE_HARD));
    winrt::check_hresult(backdrop_->SetBitmapInterpolationMode(
        DCOMPOSITION_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR));
  }

  HWND hwnd_{};
  QSize source_;
  winrt::com_ptr<IDCompositionDevice> composition_;
  winrt::com_ptr<IDCompositionTarget> target_;
  winrt::com_ptr<IDCompositionVisual> root_, backdrop_, video_;
  bool submitted_{}, front_{};
  CastViewLayout applied_;
};

}  // namespace hdrshot::windows_cast::video_detail
