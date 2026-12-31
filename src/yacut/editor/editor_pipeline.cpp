// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/editor/editor_pipeline.hpp"

#include <atomic>
#include <utility>

#include "yacut/editor/effect_gpu_cache.hpp"
#include "yacut/hal/surface.hpp"

namespace yacut::editor {
namespace {

bool is_runtime_render_fault(core::ErrorCode code) noexcept {
  return code == core::ErrorCode::surface_lost || code == core::ErrorCode::device_lost;
}

void record_runtime_fault(std::atomic<core::ErrorCode>& slot, core::ErrorCode code) noexcept {
  if (!is_runtime_render_fault(code)) {
    return;
  }
  core::ErrorCode cur = slot.load(std::memory_order_relaxed);
  while (cur != core::ErrorCode::device_lost) {
    if (cur == code) {
      return;
    }
    if (slot.compare_exchange_weak(cur, code, std::memory_order_acq_rel,
                                   std::memory_order_relaxed)) {
      return;
    }
  }
}

}  // namespace

class EditorPipeline::ObservingRenderer final : public hal::IRenderer {
 public:
  explicit ObservingRenderer(hal::IRenderer& inner)
      : inner_(inner),
        gpu_context_(inner.context(), runtime_error_),
        compositor_(inner.compositor_renderer(), runtime_error_),
        color_convert_(inner.color_convert_renderer(), runtime_error_),
        color_grade_(inner.color_grade_renderer(), runtime_error_),
        clahe_(inner.clahe_renderer(), runtime_error_),
        custom_shader_(inner.custom_shader_renderer(), runtime_error_),
        mask_(inner, runtime_error_),
        vector_(inner, runtime_error_) {}

  hal::IGpuContext& context() noexcept override { return gpu_context_; }

  hal::ICompositorRenderer* compositor_renderer() noexcept override {
    return inner_.compositor_renderer() != nullptr ? &compositor_ : nullptr;
  }

  hal::IColorConvertRenderer* color_convert_renderer() noexcept override {
    return inner_.color_convert_renderer() != nullptr ? &color_convert_ : nullptr;
  }

  hal::IColorGradeRenderer* color_grade_renderer() noexcept override {
    return inner_.color_grade_renderer() != nullptr ? &color_grade_ : nullptr;
  }

  hal::IClaheRenderer* clahe_renderer() noexcept override {
    return inner_.clahe_renderer() != nullptr ? &clahe_ : nullptr;
  }

  hal::ICustomShaderRenderer* custom_shader_renderer() noexcept override {
    return inner_.custom_shader_renderer() != nullptr ? &custom_shader_ : nullptr;
  }

  hal::IMaskRenderer* mask_renderer() noexcept override {
    return inner_.mask_renderer() != nullptr ? &mask_ : nullptr;
  }

  hal::IVectorRenderer* vector_renderer() noexcept override {
    return inner_.vector_renderer() != nullptr ? &vector_ : nullptr;
  }

  void reset_pools() noexcept override { inner_.reset_pools(); }
  void trim_caches() noexcept override { inner_.trim_caches(); }

  core::ErrorCode consume_runtime_error() noexcept {
    return runtime_error_.exchange(core::ErrorCode::none, std::memory_order_acq_rel);
  }

  void clear_runtime_error() noexcept {
    runtime_error_.store(core::ErrorCode::none, std::memory_order_release);
  }

 private:
  class ObservingGpuContext final : public hal::IGpuContext {
   public:
    ObservingGpuContext(hal::IGpuContext& inner, std::atomic<core::ErrorCode>& error_slot)
        : inner_(inner), error_slot_(error_slot) {}

    core::SerialExecutor& executor() noexcept override { return inner_.executor(); }

    core::FrameBufferPool& texture_pool(const hal::TextureDescriptor& descriptor) override {
      return inner_.texture_pool(descriptor);
    }

    core::Expected<hal::ImportedTexture> import_texture(
        const hal::ExternalTexture& external) override {
      auto res = inner_.import_texture(external);
      if (!res) {
        record_runtime_fault(error_slot_, res.error());
      }
      return res;
    }

    bool supports_platform_buffer_import() const noexcept override {
      return inner_.supports_platform_buffer_import();
    }

    bool wait_cpu(core::FrameSync sync) override { return inner_.wait_cpu(sync); }

    core::Expected<core::FrameRef> export_platform_buffer(
        const core::FrameRef& frame, hal::PixelFormat format, const hal::ColorInfo& output_color,
        const std::shared_ptr<const core::BakedColorLut3D>& output_color_lut,
        const hal::SubtitleOverlayDesc* subtitle_overlay) override {
      auto res = inner_.export_platform_buffer(frame, format, output_color, output_color_lut,
                                               subtitle_overlay);
      if (!res) {
        record_runtime_fault(error_slot_, res.error());
      }
      return res;
    }

    core::Status readback(const core::FrameRef& frame,
                          const hal::ReadbackTarget& target) override {
      const core::Status st = inner_.readback(frame, target);
      if (!st.ok()) {
        record_runtime_fault(error_slot_, st.error());
      }
      return st;
    }

   private:
    hal::IGpuContext& inner_;
    std::atomic<core::ErrorCode>& error_slot_;
  };

  class ObservingCompositor final : public hal::ICompositorRenderer {
   public:
    ObservingCompositor(hal::ICompositorRenderer* inner,
                        std::atomic<core::ErrorCode>& error_slot)
        : inner_(inner), error_slot_(error_slot) {}

    hal::RendererCapabilities query_capabilities() const noexcept override {
      return inner_->query_capabilities();
    }

    core::Task<core::Expected<hal::RenderResult>> render(const hal::RenderRequest& request,
                                                         const core::VideoToken& token) override {
      auto res = co_await inner_->render(request, token);
      if (!res) {
        record_runtime_fault(error_slot_, res.error());
      }
      co_return res;
    }

    std::chrono::nanoseconds latency() const noexcept override { return inner_->latency(); }

   private:
    hal::ICompositorRenderer* inner_;
    std::atomic<core::ErrorCode>& error_slot_;
  };

  class ObservingColorConvert final : public hal::IColorConvertRenderer {
   public:
    ObservingColorConvert(hal::IColorConvertRenderer* inner,
                          std::atomic<core::ErrorCode>& error_slot)
        : inner_(inner), error_slot_(error_slot) {}

    bool supports_input(hal::PixelFormat format) const noexcept override {
      return inner_->supports_input(format);
    }

    core::Task<core::Expected<hal::RenderResult>> render(const hal::ColorConvertRequest& request,
                                                         const core::VideoToken& token) override {
      auto res = co_await inner_->render(request, token);
      if (!res) {
        record_runtime_fault(error_slot_, res.error());
      }
      co_return res;
    }

   private:
    hal::IColorConvertRenderer* inner_;
    std::atomic<core::ErrorCode>& error_slot_;
  };

  class ObservingColorGrade final : public hal::IColorGradeRenderer {
   public:
    ObservingColorGrade(hal::IColorGradeRenderer* inner,
                        std::atomic<core::ErrorCode>& error_slot)
        : inner_(inner), error_slot_(error_slot) {}

    core::Task<core::Expected<hal::RenderResult>> render(const hal::ColorGradeRequest& request,
                                                         const core::VideoToken& token) override {
      auto res = co_await inner_->render(request, token);
      if (!res) {
        record_runtime_fault(error_slot_, res.error());
      }
      co_return res;
    }

   private:
    hal::IColorGradeRenderer* inner_;
    std::atomic<core::ErrorCode>& error_slot_;
  };

  class ObservingClahe final : public hal::IClaheRenderer {
   public:
    ObservingClahe(hal::IClaheRenderer* inner, std::atomic<core::ErrorCode>& error_slot)
        : inner_(inner), error_slot_(error_slot) {}

    core::Task<core::Expected<hal::RenderResult>> render(const hal::ClaheRequest& request,
                                                         const core::VideoToken& token) override {
      auto res = co_await inner_->render(request, token);
      if (!res) {
        record_runtime_fault(error_slot_, res.error());
      }
      co_return res;
    }

   private:
    hal::IClaheRenderer* inner_;
    std::atomic<core::ErrorCode>& error_slot_;
  };

  class ObservingCustomShader final : public hal::ICustomShaderRenderer {
   public:
    ObservingCustomShader(hal::ICustomShaderRenderer* inner,
                          std::atomic<core::ErrorCode>& error_slot)
        : inner_(inner), error_slot_(error_slot) {}

    core::Expected<hal::ShaderProgramHandle> load_program(
        const hal::ShaderProgramDesc& desc) override {
      auto res = inner_->load_program(desc);
      if (!res) {
        record_runtime_fault(error_slot_, res.error());
      }
      return res;
    }

    void unload_program(hal::ShaderProgramHandle handle) noexcept override {
      inner_->unload_program(handle);
    }

    core::Expected<core::FrameRef> upload_static_texture(
        const hal::StaticTextureDesc& desc) override {
      auto res = inner_->upload_static_texture(desc);
      if (!res) {
        record_runtime_fault(error_slot_, res.error());
      }
      return res;
    }

    core::Expected<core::FrameRef> builtin_texture(hal::BuiltinTextureKind kind) override {
      auto res = inner_->builtin_texture(kind);
      if (!res) {
        record_runtime_fault(error_slot_, res.error());
      }
      return res;
    }

    core::Task<core::Expected<hal::RenderResult>> render(const hal::CustomShaderRequest& request,
                                                         const core::VideoToken& token) override {
      auto res = co_await inner_->render(request, token);
      if (!res) {
        record_runtime_fault(error_slot_, res.error());
      }
      co_return res;
    }

   private:
    hal::ICustomShaderRenderer* inner_;
    std::atomic<core::ErrorCode>& error_slot_;
  };

  class ObservingMask final : public hal::IMaskRenderer {
   public:
    ObservingMask(hal::IRenderer& owner, std::atomic<core::ErrorCode>& error_slot)
        : owner_(owner), error_slot_(error_slot) {}

    core::Task<core::Expected<hal::RenderResult>> render(const hal::MaskApplyRequest& request,
                                                         const core::VideoToken& token) override {
      hal::IMaskRenderer* inner = owner_.mask_renderer();
      if (inner == nullptr) {
        co_return core::ErrorCode::unsupported_format;
      }
      auto res = co_await inner->render(request, token);
      if (!res) {
        record_runtime_fault(error_slot_, res.error());
      }
      co_return res;
    }

   private:
    hal::IRenderer& owner_;
    std::atomic<core::ErrorCode>& error_slot_;
  };

  class ObservingVector final : public hal::IVectorRenderer {
   public:
    ObservingVector(hal::IRenderer& owner, std::atomic<core::ErrorCode>& error_slot)
        : owner_(owner), error_slot_(error_slot) {}

    core::Task<core::Expected<hal::RenderResult>> render(const hal::VectorRenderRequest& request,
                                                         const core::VideoToken& token) override {
      hal::IVectorRenderer* inner = owner_.vector_renderer();
      if (inner == nullptr) {
        co_return core::ErrorCode::unsupported_format;
      }
      auto res = co_await inner->render(request, token);
      if (!res) {
        record_runtime_fault(error_slot_, res.error());
      }
      co_return res;
    }

   private:
    hal::IRenderer& owner_;
    std::atomic<core::ErrorCode>& error_slot_;
  };

  hal::IRenderer& inner_;
  std::atomic<core::ErrorCode> runtime_error_{core::ErrorCode::none};
  ObservingGpuContext gpu_context_;
  ObservingCompositor compositor_;
  ObservingColorConvert color_convert_;
  ObservingColorGrade color_grade_;
  ObservingClahe clahe_;
  ObservingCustomShader custom_shader_;
  ObservingMask mask_;
  ObservingVector vector_;
};

EditorPipeline::EditorPipeline(EditorRuntime& runtime, hal::IRenderer& renderer,
                               core::IFramePresenter* preview_presenter, bool enable_audio,
                               AudioPipelineConfig audio_config,
                               std::shared_ptr<hal::IRenderer> renderer_owner)
    : renderer_owner_(std::move(renderer_owner)),
      observing_renderer_(std::make_unique<ObservingRenderer>(renderer)),
      video_(runtime, *observing_renderer_, preview_presenter),
      audio_(enable_audio ? std::make_unique<AudioPipeline>(runtime, audio_config) : nullptr) {
  barrier_.add_participant(&video_);
  if (audio_ != nullptr) {
    barrier_.add_participant(audio_.get());
  }
  barrier_.set_source_positioner(
      [this](std::uint64_t epoch, std::chrono::nanoseconds target) -> core::Status {
        if (const core::Status v = video_.position_sources(epoch, target); !v.ok()) {
          return v;
        }
        if (audio_ != nullptr) {
          if (const core::Status a = audio_->position_sources(epoch, target); !a.ok()) {
            return a;
          }
        }
        return {};
      });
}

EditorPipeline::~EditorPipeline() { shutdown(); }

void EditorPipeline::sync_metrics() noexcept {
  video_.sync_sink_metrics();
  if (audio_ != nullptr) {
    audio_->sync_metrics();
  }
}

void EditorPipeline::abort_in_flight(bool permanent) noexcept {
  video_.abort_in_flight(permanent);
  if (audio_ != nullptr) {
    audio_->abort_in_flight();
  }
}

void EditorPipeline::shutdown() noexcept {
  if (audio_ != nullptr) {
    audio_->shutdown();
  }
  video_.shutdown();
}

void EditorPipeline::trim_caches() noexcept {
  if (observing_renderer_ != nullptr) {
    EffectGpuCache::trim_for_renderer(observing_renderer_.get());
    observing_renderer_->trim_caches();
  }
}

core::ErrorCode EditorPipeline::consume_runtime_error() noexcept {
  return observing_renderer_ != nullptr ? observing_renderer_->consume_runtime_error()
                                        : core::ErrorCode::none;
}

void EditorPipeline::clear_runtime_error() noexcept {
  if (observing_renderer_ != nullptr) {
    observing_renderer_->clear_runtime_error();
  }
}

VideoCompileResult EditorPipeline::compile(const EditorContent& content) {
  VideoCompileResult video_result = video_.compile(content);
  if (!video_result.ok()) {
    return video_result;
  }
  if (audio_ != nullptr) {
    const AudioCompileResult audio_result = audio_->compile(content);
    if (!audio_result.ok()) {
      video_result.status = core::ErrorCode::invalid_argument;
    }
  }
  return video_result;
}

}  // namespace yacut::editor
