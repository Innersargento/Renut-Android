#pragma once
// GPU backend subsystem Upscale: Snapdragon Game Super Resolution 2 on the scene. See upscale.cpp.
#include "gpu/core/types.h"

namespace renut::gpu {

class GpuBackend;

struct Upscale {
  explicit Upscale(GpuBackend& owner) : backend(owner) {}
  GpuBackend& backend;

  // kOpUpscaleScene (the scene's end, guest/game_fixes.cpp): the camera the scene before it was drawn with. Arms
  // the resolves that follow (the scene's depth, then its colour).
  void NativeSceneCamera(const uint32_t* w);
  // A depth resolve from the scene drawn smaller: the one the armed colour resolve takes its depth from.
  void NoteDepthResolve(const Target& source, uint32_t address, RenderFormat format);
  // The colour resolve the armed record stands for: from the scene's colour drawn smaller, into a texture at the
  // target's size (the internal resolution's). ExecuteResolve then asks Run to fill it.
  bool Wants(const Target& source, bool depth) const;
  // The scene's colour (`source`, its top-left `w` x `h`) upscaled into `dest` (made with storage, RGBA8 or RGBA16F,
  // at least `display_w` x `display_h`). False when nothing was written. Disarms.
  bool Run(Target& source, uint32_t w, uint32_t h, Resolved& dest, uint32_t display_w, uint32_t display_h);
  // The history is not the picture any more (the options changed, the scene went away).
  void Reset() { reset_ = true; }
  // How far the scene's draws move this frame, in pixels of the target (Draw: added to the viewport of a draw
  // into an upscale_scene target that goes through the viewport transform).
  float jitter_x_ = 0.f, jitter_y_ = 0.f;
  // The frame slot's sets were waited for (Targets::BeginFrame).
  void ReleaseSlot(uint32_t slot);
  void Destroy();

 private:
  bool CreatePipelines();
  // The scene's depth, drawn smaller, at the target's size in its place (sgsr2_depth.comp, guided by the upscaled
  // colour in `dest` and the scene's in `low_color`). `params`: Run's push constants.
  void DisplayDepth(Resolved& depth, RenderTexture* low_color, Resolved& dest, uint32_t display_w,
                    uint32_t display_h, const void* params, uint32_t params_size);
  bool EnsureImages(uint32_t render_w, uint32_t render_h, uint32_t display_w, uint32_t display_h,
                    RenderFormat input_format, uint32_t input_samples);
  void NextJitter(uint32_t render_w, uint32_t display_w);

  // The record's camera, waiting for its colour resolve.
  bool armed_ = false;
  float view_proj_[16] = {};
  float prev_view_proj_[16] = {};
  bool prev_valid_ = false;
  float camera_pos_[3] = {}, camera_forward_[3] = {}, fov_y_ = 0.f;
  float prev_camera_pos_[3] = {}, prev_camera_forward_[3] = {}, prev_fov_y_ = 0.f;
  uint32_t camera_object_ = 0, prev_camera_object_ = 0;
  bool camera_valid_ = false;
  uint64_t depth_key_ = 0;
  uint32_t depth_address_ = 0;
  uint64_t last_run_frame_ = UINT64_MAX;
  bool reset_ = true;
  uint32_t jitter_index_ = 0;
  // The jitter the armed scene was drawn with.
  float drawn_jitter_x_ = 0.f, drawn_jitter_y_ = 0.f;
  // Pipelines (one convert, an upscale per output format), their layouts and samplers.
  bool failed_ = false;
  VkShaderModule convert_module_ = VK_NULL_HANDLE, upscale_module_[2] = {}, depth_module_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout convert_set_layout_ = VK_NULL_HANDLE, upscale_set_layout_ = VK_NULL_HANDLE,
                        depth_set_layout_ = VK_NULL_HANDLE;
  VkPipelineLayout convert_layout_ = VK_NULL_HANDLE, upscale_layout_ = VK_NULL_HANDLE, depth_layout_ = VK_NULL_HANDLE;
  VkPipeline convert_pipeline_ = VK_NULL_HANDLE, upscale_pipeline_[2] = {};  // [0] RGBA16F, [1] RGBA8
  VkPipeline depth_pipeline_ = VK_NULL_HANDLE;
  VkSampler nearest_ = VK_NULL_HANDLE, linear_ = VK_NULL_HANDLE;
  // Three sets a run (convert, upscale, depth).
  static constexpr uint32_t kSetsPerSlot = 9;
  VkDescriptorPool pool_[kPlumeFramesInFlight] = {};
  uint32_t pool_used_[kPlumeFramesInFlight] = {};
  // The images: motion and depth clip, colour as YCoCg (render size), the two histories (display size), and the
  // scene's samples averaged when it is multisampled.
  std::unique_ptr<RenderTexture> motion_, ycocg_, history_[2], averaged_;
  uint32_t render_w_ = 0, render_h_ = 0, display_w_ = 0, display_h_ = 0;
  RenderFormat averaged_format_ = RenderFormat::UNKNOWN;
  uint32_t history_index_ = 0;
  uint64_t failures_ = 0;
};

}  // namespace renut::gpu
