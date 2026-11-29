// Vulkan context set-up and tear-down and the GPU backend's worker loop.
#include "gpu/core/internal.h"
#include "platform/log.h"
#include "platform/settings.h"
#include "plume/shaders/host_shaders.h"

namespace renut::gpu {

bool NeedsPerDrawTextures(const VkPhysicalDeviceLimits& limits) {
  // Sets 0-3 are the bindless heaps below, set 4 the constant files (CreateConstantBuffers); every
  // stage sees all of them. A driver that takes a layout past its limits need not refuse it: the
  // Mali-G52 (r34p0) made a 5-set layout and then faulted inside vkCreatePipelineLayout.
  return limits.maxBoundDescriptorSets < 5 ||
         limits.maxPerStageDescriptorSampledImages < kMaxTextures2D + kMaxTextures3D + kMaxTexturesCube ||
         limits.maxPerStageDescriptorSamplers < kMaxSamplers;
}

std::string MissingDescriptorLimits(const VkPhysicalDeviceLimits& limits, const VkPhysicalDeviceFeatures& features) {
  if (!NeedsPerDrawTextures(limits)) return {};
  // The per-draw set (DrawTextureSet): 32 of each kind in one set, the constants in a second.
  constexpr uint32_t slots = spirv::kPerDrawTextureSlots;
  std::string missing;
  const auto need = [&](bool ok, std::string what) {
    if (ok) return;
    if (!missing.empty()) missing += "; ";
    missing += what;
  };
  need(limits.maxBoundDescriptorSets >= 2,
       std::format("{} conjuntos de descritores, 2 usados", limits.maxBoundDescriptorSets));
  need(limits.maxPerStageDescriptorSampledImages >= 3 * slots,
       std::format("{} texturas por estágio, {} usadas", limits.maxPerStageDescriptorSampledImages, 3 * slots));
  need(limits.maxPerStageDescriptorSamplers >= slots,
       std::format("{} samplers por estágio, {} usados", limits.maxPerStageDescriptorSamplers, slots));
  need(limits.maxDescriptorSetUniformBuffersDynamic >= kConstantBindings,
       std::format("{} uniform buffers dinâmicos, {} usados", limits.maxDescriptorSetUniformBuffersDynamic,
                   kConstantBindings));
  need(features.shaderSampledImageArrayDynamicIndexing, "sem shaderSampledImageArrayDynamicIndexing");
  return missing;
}

bool GpuBackend::SetupContext() {
  // Direct3D's doorbell wakes the worker through this (native_d3d.h).
  native_d3d::SetWake([this] { wake_.Set(); });
  auto* renderer = PlumeRenderer::Get();
  if (!renderer) {
    REXLOG_CAT_ERROR(rex::log::renut, "Renut: Plume GPU backend without a Plume renderer");
    return false;
  }
  device_ = renderer->device();
  queue_ = renderer->queue();
  miss_dump_directory_ = g_miss_dump_directory;
  pipelines.store_ = std::make_unique<ShaderStore>();

  // Descriptor sets: the recompiled shaders' bindless heaps (register t0 in
  // spaces 0..2 and s0 in space 3 map to set N, binding 0).
  RenderDescriptorRange range_2d(RenderDescriptorRangeType::TEXTURE, 0, kMaxTextures2D);
  RenderDescriptorRange range_3d(RenderDescriptorRangeType::TEXTURE, 0, kMaxTextures3D);
  RenderDescriptorRange range_cube(RenderDescriptorRangeType::TEXTURE, 0, kMaxTexturesCube);
  RenderDescriptorRange range_samplers(RenderDescriptorRangeType::SAMPLER, 0, kMaxSamplers);
  // Per-draw textures: the heaps are only copied from (DrawTextureSet), so they are plain sets - Plume's
  // boundless ones are update-after-bind, which such a device need not have - and the pipeline layout is made
  // of the draw set and the constants instead (CreateConstantBuffers).
  per_draw_textures_ = PlumePerDrawTextures();
  const bool boundless = !per_draw_textures_;
  RenderDescriptorSetDesc sets[] = {
      RenderDescriptorSetDesc(&range_2d, 1, boundless, kMaxTextures2D),
      RenderDescriptorSetDesc(&range_3d, 1, boundless, kMaxTextures3D),
      RenderDescriptorSetDesc(&range_cube, 1, boundless, kMaxTexturesCube),
      RenderDescriptorSetDesc(&range_samplers, 1, boundless, kMaxSamplers),
  };
  RenderPushConstantRange push(0, 0, 0, kPushBytes,
                               RenderShaderStageFlag::VERTEX | RenderShaderStageFlag::GEOMETRY |
                                   RenderShaderStageFlag::PIXEL);
  layout_ = device_->createPipelineLayout(
      RenderPipelineLayoutDesc(&push, 1, per_draw_textures_ ? nullptr : sets, per_draw_textures_ ? 0 : 4, false, true));
  set_2d_ = device_->createDescriptorSet(sets[0]);
  set_3d_ = device_->createDescriptorSet(sets[1]);
  set_cube_ = device_->createDescriptorSet(sets[2]);
  set_samplers_ = device_->createDescriptorSet(sets[3]);
  if (!layout_ || !set_2d_ || !set_3d_ || !set_cube_ || !set_samplers_) {
    REXLOG_CAT_ERROR(rex::log::renut, "Renut: Plume pipeline layout unavailable");
    return false;
  }

  // Descriptor 0 is the fallback the rest of the heap falls back to; the
  // samplers a draw actually asks for are built on demand from its fetch
  // constants.
  samplers_[kSamplerDefault] = device_->createSampler(RenderSamplerDesc());
  if (!samplers_[kSamplerDefault]) {
    REXLOG_CAT_ERROR(rex::log::renut, "Renut: Plume default sampler unavailable");
    return false;
  }
  set_samplers_->setSampler(kSamplerDefault, samplers_[kSamplerDefault].get());
  // A copy reads every entry it names: none may be unwritten (a sampler heap slot is, until its sampler).
  if (per_draw_textures_) {
    for (uint32_t i = 0; i < kMaxSamplers; ++i) set_samplers_->setSampler(i, samplers_[kSamplerDefault].get());
  }
  textures.next_sampler_ = kSamplerDefault + 1;

  {
    const uint64_t total_ram = renutPhysicalMemoryBytes();
    const int32_t mode = renut::GetSettings().plume_low_memory.Get();
    low_memory_ = mode < 0 ? total_ram < (6ull << 30) : mode > 0;
    if (low_memory_) {
      // Showdown Town has peaked at 126 MB of ring a frame on a big device; a
      // slice this size overflows there and costs a drain of the GPU each
      // time, which is the price of not holding 256 MB of RAM for it.
      upload_slice_size_ = 64ull << 20;
      streams.kept_budget_ = 96ull << 20;
      max_texture_dim_ = 512;
      targets.texture_budget_ = 256ull << 20;
    }
    if (const int32_t dim = renut::GetSettings().plume_texture_max_dim.Get(); dim > 0) max_texture_dim_ = uint32_t(dim);
    REXLOG_CAT_INFO(rex::log::renut, "Renut: Plume memory profile {}: {} MB of RAM, ring {} MB a slice, kept streams {} MB, textures "
                "{} MB over {} px",
                low_memory_ ? "low" : "full", total_ram >> 20, upload_slice_size_ >> 20, streams.kept_budget_ >> 20,
                targets.texture_budget_ >> 20, max_texture_dim_);
  }
  {
    // Adreno has BC1-BC5 sampling, Mali does not: asked of the driver, since
    // Plume does not report it.
    VkPhysicalDeviceFeatures features{};
    vkGetPhysicalDeviceFeatures(static_cast<VulkanDevice*>(device_)->physicalDevice, &features);
    bc_supported_ = features.textureCompressionBC == VK_TRUE;
    // ARM's own driver (not PanVK, which takes the path Turnip does) with no BC but ETC2, the Mali-G52: the BC
    // blocks are transcoded to the ETC2/EAC blocks of the same size (etc2_transcode.h) and the layer makes the
    // BC images in those formats, so the textures keep the block path's size instead of four to eight times it
    // in RGBA8. Measured on that GPU only; every other device without BC keeps the RGBA8 decoder.
    const bool mali = PlumeArmDriver();
    etc2_transcode_ = mali && !bc_supported_ && features.textureCompressionETC2 == VK_TRUE;
    PlumeSetBcAsEtc2(etc2_transcode_);
    // A 3D image of a block format is not a given (the stacked textures need one): asked per
    // format, with the usage Plume gives every texture.
    if (BlockTextures()) {
      const VkPhysicalDevice physical = static_cast<VulkanDevice*>(device_)->physicalDevice;
      const VkFormat bc_formats[] = {VK_FORMAT_UNDEFINED,        VK_FORMAT_BC1_RGBA_UNORM_BLOCK,
                                     VK_FORMAT_BC2_UNORM_BLOCK,  VK_FORMAT_BC3_UNORM_BLOCK,
                                     VK_FORMAT_BC4_UNORM_BLOCK,  VK_FORMAT_BC5_UNORM_BLOCK};
      const VkFormat etc_formats[] = {VK_FORMAT_UNDEFINED,
                                      VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK,
                                      VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK,
                                      VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK,
                                      VK_FORMAT_EAC_R11_UNORM_BLOCK,
                                      VK_FORMAT_EAC_R11G11_UNORM_BLOCK};
      for (uint32_t kind = 1; kind < 6; ++kind) {
        VkImageFormatProperties props{};
        const VkResult result = vkGetPhysicalDeviceImageFormatProperties(
            physical, etc2_transcode_ ? etc_formats[kind] : bc_formats[kind], VK_IMAGE_TYPE_3D,
            VK_IMAGE_TILING_OPTIMAL,
            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 0, &props);
        if (result == VK_SUCCESS && props.maxExtent.depth >= 32) bc3d_mask_ |= 1u << kind;
      }
      REXLOG_CAT_INFO(rex::log::renut, "Renut: Plume {} 3D images (BC1..BC5 mask): {:#x}", etc2_transcode_ ? "ETC2/EAC" : "BC",
                  bc3d_mask_);
    }
    // ARM's own driver, as above.
    trail_device_default_ = PlumeArmDriver();
    swap.trail_ = trail_device_default_;
  }
  swap.bc_mode_ = uint32_t(std::clamp(renut::GetSettings().plume_bc_textures.Get(), 0, 1));
  REXLOG_CAT_INFO(rex::log::renut, "Renut: Plume BC textures: device {}, mode {}",
              bc_supported_     ? "samples BC1-BC5"
              : etc2_transcode_ ? "has no BC, transcoded to ETC2/EAC"
                                : "has no BC",
              swap.bc_mode_ ? "on" : "off");
  texture_quality_ = uint32_t(std::clamp(renut::GetSettings().plume_texture_quality.Get(), 0, 2));
  REXLOG_CAT_INFO(rex::log::renut, "Renut: Plume texture quality: {}",
              texture_quality_ == 0 ? "full" : texture_quality_ == 1 ? "half" : "quarter");
  aniso_max_ = AnisoLevel(renut::GetSettings().plume_aniso_max.Get());
  REXLOG_CAT_INFO(rex::log::renut, "Renut: Plume anisotropic filtering: up to {}x", aniso_max_);
  targets.shadow_scale_ = 4 - uint32_t(std::clamp(renut::GetSettings().plume_shadow_quality.Get(), 0, 2));
  REXLOG_CAT_INFO(rex::log::renut, "Renut: Plume shadow map resolution: {}/4 of the guest's", targets.shadow_scale_);
  targets.internal_scale_ = 4 - uint32_t(std::clamp(renut::GetSettings().plume_internal_resolution.Get(), 0, 2));
  REXLOG_CAT_INFO(rex::log::renut, "Renut: Plume internal resolution: {}/4 of the guest's", targets.internal_scale_);
  targets.ReadReflectionOption();
  REXLOG_CAT_INFO(rex::log::renut, "Renut: Plume water reflections: {}",
              targets.reflection_off_ ? std::string("off") : std::format("{}/4 of the guest's", targets.reflection_scale_));
  {
    const int32_t msaa = std::clamp(renut::GetSettings().msaa.Get(), 0, 2);
    targets.msaa_samples_ = msaa == 1 ? 2u : msaa == 2 ? 4u : 1u;
    REXLOG_CAT_INFO(rex::log::renut, "Renut: Plume scene MSAA: {}", msaa == 0 ? "off" : msaa == 1 ? "up to 2x" : "up to 4x");
  }
  // One slice per frame in flight, after the permanent allocations.
  const uint64_t upload_bytes = upload_slice_size_ * kPlumeFramesInFlight + 4096;
  draw.upload_ = device_->createBuffer(RenderBufferDesc::UploadBuffer(
      upload_bytes, RenderBufferFlag::VERTEX | RenderBufferFlag::INDEX | RenderBufferFlag::CONSTANT |
                        RenderBufferFlag::DEVICE_ADDRESSABLE | RenderBufferFlag::STORAGE));
  if (!draw.upload_) {
    REXLOG_CAT_ERROR(rex::log::renut, "Renut: Plume upload buffer unavailable");
    return false;
  }
  upload_data_ = static_cast<uint8_t*>(draw.upload_->map());
  upload_address_ = draw.upload_->getDeviceAddress();
  if (!CreateConstantBuffers()) {
    REXLOG_CAT_ERROR(rex::log::renut, "Renut: Plume constant buffers unavailable");
    return false;
  }
  if (rex::IPhysicalWriteWatch* watch = renut::host::WriteWatch()) watch_handle_ = watch->AddWriteListener(write_listener_);

  for (auto& list : lists_) list = queue_->createCommandList();
  targets.list_ = lists_[0].get();
  hiz.mode_ = uint32_t(std::clamp(renut::GetSettings().plume_hiz.Get(), 0, 2));
  no_shadows_ = renut::GetSettings().plume_no_shadows.Get();
  no_bloom_ = renut::GetSettings().plume_no_bloom.Get();
  swap.adaptive_mode_ = uint32_t(std::clamp(renut::GetSettings().plume_adaptive_patches.Get(), 0, 1));
  if (no_shadows_) swap.shadow_min_indices_ = UINT32_MAX;
  recorder.fence_ = device_->createCommandFence();

  // Fallback textures: opaque white, for every slot without a texture yet.
  white_2d_ = device_->createTexture(RenderTextureDesc::Texture2D(1, 1, 1, RenderFormat::R8G8B8A8_UNORM));
  white_3d_ = device_->createTexture(RenderTextureDesc::Texture3D(1, 1, 1, 1, RenderFormat::R8G8B8A8_UNORM));
  RenderTextureDesc cube = RenderTextureDesc::Texture(RenderTextureDimension::TEXTURE_2D, 1, 1, 1, 1, 6,
                                                      RenderFormat::R8G8B8A8_UNORM, RenderTextureFlag::CUBE);
  white_cube_ = device_->createTexture(cube);
  RenderTextureViewDesc cube_view;
  cube_view.format = RenderFormat::R8G8B8A8_UNORM;
  cube_view.dimension = RenderTextureViewDimension::TEXTURE_CUBE;
  white_cube_view_ = white_cube_->createTextureView(cube_view);

  // Qualcomm's own driver hands a geometry shader positions that are not the vertex shader's when it reads them
  // from gl_in[]: its forms read them from a location the layer has the vertex shaders write as well
  // (spirv_position_varying.h).
  if (PlumeQualcommDriver()) {
    draw.rect_list_gs_ = device_->createShader(k_rect_list_position_geom, sizeof(k_rect_list_position_geom), "main",
                                               RenderShaderFormat::SPIRV);
    draw.point_list_gs_ = device_->createShader(k_point_list_position_geom, sizeof(k_point_list_position_geom),
                                                "main", RenderShaderFormat::SPIRV);
  } else {
    draw.rect_list_gs_ = device_->createShader(k_rect_list_geom, sizeof(k_rect_list_geom), "main",
                                               RenderShaderFormat::SPIRV);
    draw.point_list_gs_ = device_->createShader(k_point_list_geom, sizeof(k_point_list_geom), "main",
                                                RenderShaderFormat::SPIRV);
  }

  streams.upload_used_ = 0;
  uint64_t white = streams.Allocate(4 * 6, 256);
  std::memset(draw.Pointer(white), 0xFF, 4 * 6);
  zero_offset_ = streams.Allocate(64, 16);
  std::memset(draw.Pointer(zero_offset_), 0, 64);
  // Everything after these belongs to a frame's slice.
  targets.slice_origin_ = (streams.upload_used_ + 255) & ~255ull;
  recorder.L()->begin();
  recorder.L()->barriers(RenderBarrierStage::COPY,
                  std::array{RenderTextureBarrier(white_2d_.get(), RenderTextureLayout::COPY_DEST),
                             RenderTextureBarrier(white_3d_.get(), RenderTextureLayout::COPY_DEST),
                             RenderTextureBarrier(white_cube_.get(), RenderTextureLayout::COPY_DEST)}
                      .data(),
                  3);
  auto footprint = RenderTextureCopyLocation::PlacedFootprint(draw.upload_.get(), RenderFormat::R8G8B8A8_UNORM,
                                                              1, 1, 1, 64, white);
  recorder.L()->copyTextureRegion(RenderTextureCopyLocation::Subresource(white_2d_.get()), footprint);
  recorder.L()->copyTextureRegion(RenderTextureCopyLocation::Subresource(white_3d_.get()), footprint);
  for (uint32_t face = 0; face < 6; ++face) {
    recorder.L()->copyTextureRegion(RenderTextureCopyLocation::Subresource(white_cube_.get(), 0, face), footprint);
  }
  recorder.L()->barriers(RenderBarrierStage::GRAPHICS,
                  std::array{RenderTextureBarrier(white_2d_.get(), RenderTextureLayout::SHADER_READ),
                             RenderTextureBarrier(white_3d_.get(), RenderTextureLayout::SHADER_READ),
                             RenderTextureBarrier(white_cube_.get(), RenderTextureLayout::SHADER_READ)}
                      .data(),
                  3);
  recorder.L()->end();
  const RenderCommandList* lists = targets.list_;
  queue_->executeCommandLists(&lists, 1, nullptr, 0, nullptr, 0, recorder.fence_.get());
  queue_->waitForCommandFence(recorder.fence_.get());
  for (uint32_t i = 0; i < kMaxTextures2D; ++i) {
    set_2d_->setTexture(i, white_2d_.get(), RenderTextureLayout::SHADER_READ);
  }
  for (uint32_t i = 0; i < kMaxTextures3D; ++i) {
    set_3d_->setTexture(i, white_3d_.get(), RenderTextureLayout::SHADER_READ);
  }
  for (uint32_t i = 0; i < kMaxTexturesCube; ++i) {
    set_cube_->setTexture(i, white_cube_.get(), RenderTextureLayout::SHADER_READ,
                          white_cube_view_.get());
  }
  draw.lookup_budget_us_ = uint64_t(renut::GetSettings().plume_pipeline_lookup_ms.Get()) * 1000;
  draw.lookup_here_ = draw.lookup_budget_us_ && PlumePipelineLookupSupported();
  REXLOG_CAT_INFO(rex::log::renut,
              "Renut: Plume pipelines: async compile, {}, a draw with neither its pipeline nor a stand-in builds it "
              "at once, boolean registers read from the shared block",
              draw.lookup_here_ ? std::format("cache lookups at the draw up to {} ms a frame", draw.lookup_budget_us_ / 1000)
                           : std::string("no cache lookups at the draw"));
  targets.BeginFrame();
  REXLOG_CAT_INFO(rex::log::renut, "Renut: Plume GPU backend ready ({} frames in flight, upload {} MB at {:X})",
              kPlumeFramesInFlight, upload_bytes >> 20, upload_address_);
  pipelines.StartRecipes();
  device_watch_stop_ = false;
  device_watch_.thread = std::thread([this] {
    while (!device_watch_stop_.load()) {
      if (PlumeDeviceLost()) {
        recorder.ReportDeviceLost();
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
  });
  return true;
}

// The worker's loop. The lists the game's Direct3D published are run as they
// come (the doorbell wakes it); the primary ring is not read, only kept moving:
// a write pointer that advanced is taken as consumed and the read pointer is
// written back, which is all Direct3D looks at.
void GpuBackend::RunWorkerLoop() {
  uint32_t idle = 0;
  while (worker_running_) {
    bool worked = false;
    if (NativeWorkPending()) {
      RunNativeWork();
      worked = true;
    }
    // Predicted pipelines of models that loaded: while a scene start holds its
    // loading screen the game draws nothing (game_fixes.cpp, sub_822BBE58), and
    // the hold waits for these to be queued.
    if (g_predict.queued.load(std::memory_order_relaxed) && pipelines.PredictPipelines()) worked = true;
    if (worked) {
      idle = 0;
      continue;
    }
    // Out of commands: spin for new ones, since waiting on the event costs more
    // than the wait is worth; it is waited on after a while to let the core rest.
    if (++idle > 500) {
      wake_.WaitFor(std::chrono::milliseconds(5));
    }
    std::this_thread::yield();
  }
}

void GpuBackend::ShutdownContext() {
  recorder.SyncRecorder();
  native_d3d::SetWake({});
  device_watch_stop_ = true;
  if (device_watch_.thread.joinable()) device_watch_.thread.join();
  pipelines.StopPipelineWorker();
  pipelines.StopRecipes();
  if (recorder.list_open_) {
    recorder.L()->end();
    recorder.list_open_ = false;
  }
  // Frames may still be running; nothing below may be freed under them.
  if (auto* renderer = PlumeRenderer::Get()) renderer->WaitForAllSlots();
  pipelines.pipelines_.clear();
  draw.standins_.clear();
  draw.pipeline_memo_.Clear();
  targets.framebuffers_.clear();
  ++targets.object_epoch_;
  targets.targets_.clear();
  targets.resolved_.clear();
  targets.InvalidateResolvedLookups();
  ++draw.export_epoch_;
  streams.exports_.clear();
  streams.patch_grids_.clear();
  watch_handle_.Reset();
  ++draw.stream_epoch_;
    streams.kept_streams_.clear();
  streams.kept_memo_.Clear();
  streams.kept_bytes_ = 0;
  for (auto& retired : streams.retired_buffers_) retired.clear();
  for (auto& buffer : streams.writeback_buffers_) buffer.reset();
  for (auto& list : streams.writebacks_) list.clear();
  shaders.shader_lookup_.clear();
  shaders.shader_memo_.Clear();
  shaders.patched_shaders_.clear();
  shaders.identity_shaders_.clear();
  shaders.identity_memo_.Clear();
  shaders.shaders_.clear();
  if (draw.upload_) draw.upload_->unmap();
  draw.upload_.reset();
  {
    VkDevice vk_device = static_cast<VulkanDevice*>(device_)->vk;
    patches.DestroyDepthResolve();
    if (patches.pack_pipeline_ != VK_NULL_HANDLE) vkDestroyPipeline(vk_device, patches.pack_pipeline_, nullptr);
    if (pack_layout_ != VK_NULL_HANDLE) vkDestroyPipelineLayout(vk_device, pack_layout_, nullptr);
    if (pack_module_ != VK_NULL_HANDLE) vkDestroyShaderModule(vk_device, pack_module_, nullptr);
    patches.pack_pipeline_ = VK_NULL_HANDLE;
    pack_layout_ = VK_NULL_HANDLE;
    pack_module_ = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < 2; ++i) {
      if (patches.patch_pipelines_[i] != VK_NULL_HANDLE) vkDestroyPipeline(vk_device, patches.patch_pipelines_[i], nullptr);
      if (patch_modules_[i] != VK_NULL_HANDLE) vkDestroyShaderModule(vk_device, patch_modules_[i], nullptr);
      patches.patch_pipelines_[i] = VK_NULL_HANDLE;
      patch_modules_[i] = VK_NULL_HANDLE;
    }
    if (patches.patch_layout_ != VK_NULL_HANDLE) vkDestroyPipelineLayout(vk_device, patches.patch_layout_, nullptr);
    patches.patch_layout_ = VK_NULL_HANDLE;
    for (auto& buffer : patches.patch_out_) buffer.reset();
    resolve.stencil_staging_.reset();
    resolve.packed_staging_.reset();
    if (constants_pool_ != VK_NULL_HANDLE) vkDestroyDescriptorPool(vk_device, constants_pool_, nullptr);
    if (constants_set_layout_ != VK_NULL_HANDLE) {
      vkDestroyDescriptorSetLayout(vk_device, constants_set_layout_, nullptr);
    }
    constants_pool_ = VK_NULL_HANDLE;
    constants_set_layout_ = VK_NULL_HANDLE;
    constants_set_ = VK_NULL_HANDLE;
    DestroyDrawTextureSets();
  }
}

void GpuBackend::DestroyDrawTextureSets() {
  VkDevice vk_device = static_cast<VulkanDevice*>(device_)->vk;
  for (DrawTextureSets& sets : draw_texture_sets_) {
    for (VkDescriptorPool pool : sets.pools) vkDestroyDescriptorPool(vk_device, pool, nullptr);
    sets = DrawTextureSets{};
  }
  if (draw_set_layout_ != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(vk_device, draw_set_layout_, nullptr);
  draw_set_layout_ = VK_NULL_HANDLE;
}

void GpuBackend::ResetDrawTextureSets(uint32_t slot) {
  if (!per_draw_textures_) return;
  VkDevice vk_device = static_cast<VulkanDevice*>(device_)->vk;
  DrawTextureSets& sets = draw_texture_sets_[slot];
  for (VkDescriptorPool pool : sets.pools) vkResetDescriptorPool(vk_device, pool, 0);
  sets.current = 0;
  sets.cache.clear();
}

VkDescriptorSet GpuBackend::DrawTextureSet(const uint32_t* textures_2d, const uint32_t* textures_3d,
                                           const uint32_t* cubes, const uint32_t* samplers) {
  constexpr uint32_t n = spirv::kPerDrawTextureSlots;
  DrawTextureSets& sets = draw_texture_sets_[slot_];
  if (sets.epoch != heap_epoch_) {
    sets.cache.clear();
    sets.epoch = heap_epoch_;
  }
  const uint32_t* kinds[4] = {textures_2d, textures_3d, cubes, samplers};
  constexpr uint32_t sizes[4] = {kMaxTextures2D, kMaxTextures3D, kMaxTexturesCube, kMaxSamplers};
  DrawTextureKey key;
  for (uint32_t k = 0; k < 4; ++k) {
    for (uint32_t i = 0; i < n; ++i) key.index[k * n + i] = uint16_t(kinds[k][i] < sizes[k] ? kinds[k][i] : 0);
  }
  const auto [it, inserted] = sets.cache.try_emplace(key, VK_NULL_HANDLE);
  if (!inserted) return it->second;

  VkDevice vk_device = static_cast<VulkanDevice*>(device_)->vk;
  VkDescriptorSet set = VK_NULL_HANDLE;
  for (;;) {
    if (sets.current == sets.pools.size()) {
      // A pool holds a few hundred draws' sets; a frame that needs more takes another.
      constexpr uint32_t kSetsPerPool = 512;
      const VkDescriptorPoolSize sizes_of_pool[2] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 3 * n * kSetsPerPool},
                                                     {VK_DESCRIPTOR_TYPE_SAMPLER, n * kSetsPerPool}};
      VkDescriptorPoolCreateInfo pool_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
      pool_info.maxSets = kSetsPerPool;
      pool_info.poolSizeCount = 2;
      pool_info.pPoolSizes = sizes_of_pool;
      VkDescriptorPool pool = VK_NULL_HANDLE;
      if (vkCreateDescriptorPool(vk_device, &pool_info, nullptr, &pool) != VK_SUCCESS) {
        sets.cache.erase(it);
        return VK_NULL_HANDLE;
      }
      sets.pools.push_back(pool);
    }
    VkDescriptorSetAllocateInfo allocate = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorPool = sets.pools[sets.current];
    allocate.descriptorSetCount = 1;
    allocate.pSetLayouts = &draw_set_layout_;
    const VkResult result = vkAllocateDescriptorSets(vk_device, &allocate, &set);
    if (result == VK_SUCCESS) break;
    if (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL) {
      sets.cache.erase(it);
      return VK_NULL_HANDLE;
    }
    ++sets.current;
  }
  const VkDescriptorSet heaps[4] = {
      static_cast<VulkanDescriptorSet*>(set_2d_.get())->vk, static_cast<VulkanDescriptorSet*>(set_3d_.get())->vk,
      static_cast<VulkanDescriptorSet*>(set_cube_.get())->vk, static_cast<VulkanDescriptorSet*>(set_samplers_.get())->vk};
  VkCopyDescriptorSet copies[4 * n];
  for (uint32_t k = 0; k < 4; ++k) {
    for (uint32_t i = 0; i < n; ++i) {
      VkCopyDescriptorSet& copy = copies[k * n + i];
      copy = {VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET};
      copy.srcSet = heaps[k];
      copy.srcBinding = 0;
      copy.srcArrayElement = key.index[k * n + i];
      copy.dstSet = set;
      copy.dstBinding = k;
      copy.dstArrayElement = i;
      copy.descriptorCount = 1;
    }
  }
  vkUpdateDescriptorSets(vk_device, 0, nullptr, 4 * n, copies);
  ++sets.built;
  it->second = set;
  return set;
}

// Set 4 of the pipeline layout: the stages' constant files and the shared
// block as dynamic uniform buffers over the upload ring. Plume has no dynamic
// descriptors, so the set is built in Vulkan and the layout Plume made is
// rebuilt with it appended - sets 0 to 3 and the push constants unchanged.
bool GpuBackend::CreateConstantBuffers() {
  VkDevice vk_device = static_cast<VulkanDevice*>(device_)->vk;
  auto* layout = static_cast<VulkanPipelineLayout*>(layout_.get());
  VkDescriptorSetLayoutBinding bindings[kConstantBindings] = {};
  for (uint32_t i = 0; i < kConstantBindings; ++i) {
    bindings[i].binding = i;
    bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    bindings[i].descriptorCount = 1;
    bindings[i].stageFlags =
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_GEOMETRY_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
  }
  VkDescriptorSetLayoutCreateInfo set_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  set_info.bindingCount = kConstantBindings;
  set_info.pBindings = bindings;
  if (vkCreateDescriptorSetLayout(vk_device, &set_info, nullptr, &constants_set_layout_) != VK_SUCCESS) {
    return false;
  }
  std::vector<VkDescriptorSetLayout> set_layouts;
  if (per_draw_textures_) {
    // Set 0: the draw's own 2D, 3D, cube textures and samplers, 32 of each (DrawTextureSet); set 1 below.
    VkDescriptorSetLayoutBinding textures[4] = {};
    for (uint32_t k = 0; k < 4; ++k) {
      textures[k].binding = k;
      textures[k].descriptorType = k == 3 ? VK_DESCRIPTOR_TYPE_SAMPLER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
      textures[k].descriptorCount = spirv::kPerDrawTextureSlots;
      textures[k].stageFlags =
          VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_GEOMETRY_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo textures_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    textures_info.bindingCount = 4;
    textures_info.pBindings = textures;
    if (vkCreateDescriptorSetLayout(vk_device, &textures_info, nullptr, &draw_set_layout_) != VK_SUCCESS) {
      return false;
    }
    set_layouts.push_back(draw_set_layout_);
  } else {
    for (VulkanDescriptorSetLayout* set_layout : layout->descriptorSetLayouts) set_layouts.push_back(set_layout->vk);
    if (set_layouts.size() != 4) return false;
  }
  set_layouts.push_back(constants_set_layout_);
  if (set_layouts.size() != ConstantSet() + 1) return false;
  VkPipelineLayoutCreateInfo layout_info = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  layout_info.setLayoutCount = uint32_t(set_layouts.size());
  layout_info.pSetLayouts = set_layouts.data();
  layout_info.pushConstantRangeCount = uint32_t(layout->pushConstantRanges.size());
  layout_info.pPushConstantRanges = layout->pushConstantRanges.data();
  VkPipelineLayout extended = VK_NULL_HANDLE;
  if (vkCreatePipelineLayout(vk_device, &layout_info, nullptr, &extended) != VK_SUCCESS) return false;
  vkDestroyPipelineLayout(vk_device, layout->vk, nullptr);
  layout->vk = extended;

  VkDescriptorPoolSize pool_size = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, kConstantBindings};
  VkDescriptorPoolCreateInfo pool_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pool_info.maxSets = 1;
  pool_info.poolSizeCount = 1;
  pool_info.pPoolSizes = &pool_size;
  if (vkCreateDescriptorPool(vk_device, &pool_info, nullptr, &constants_pool_) != VK_SUCCESS) return false;
  VkDescriptorSetAllocateInfo allocate = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  allocate.descriptorPool = constants_pool_;
  allocate.descriptorSetCount = 1;
  allocate.pSetLayouts = &constants_set_layout_;
  if (vkAllocateDescriptorSets(vk_device, &allocate, &constants_set_) != VK_SUCCESS) return false;
  const VkBuffer ring = static_cast<VulkanBuffer*>(draw.upload_.get())->vk;
  VkDescriptorBufferInfo infos[kConstantBindings];
  static_assert(RENUT_SHARED_HOT_SIZE % 16 == 0 && RENUT_SHARED_SIZE % 16 == 0);
  for (uint32_t i = 0; i < kSharedHotBinding; ++i) infos[i] = {ring, 0, kConstantChunkSize};
  infos[kSharedHotBinding] = {ring, 0, RENUT_SHARED_HOT_SIZE};
  infos[kSharedColdBinding] = {ring, 0, RENUT_SHARED_SIZE - RENUT_SHARED_HOT_SIZE};
  // The whole vertex file, through both of its declarations.
  infos[kRelBinding] = {ring, 0, kStageConstantSize};
  infos[kRelBinding + 1] = {ring, 0, kStageConstantSize};
  VkWriteDescriptorSet writes[kConstantBindings] = {};
  for (uint32_t i = 0; i < kConstantBindings; ++i) {
    writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[i].dstSet = constants_set_;
    writes[i].dstBinding = i;
    writes[i].descriptorCount = 1;
    writes[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    writes[i].pBufferInfo = &infos[i];
  }
  vkUpdateDescriptorSets(vk_device, kConstantBindings, writes, 0, nullptr);
  return true;
}

}  // namespace renut::gpu
