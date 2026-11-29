// The detail and grass distance options (renut_lod_distance, renut_grass_distance). Ported from reNut's for the
// PC (src/renut_engine/game/lod.cpp of masterspike52/reNut); this executable's addresses were matched to the PC
// ones by their code and callers.
//
// Models: sub_82B67FE0 (PC sub_82BC3F98) picks a model's level of detail; its two callers, sub_82318E18 and
// sub_823AB368, pass f1 = distance scale and f2 = bias. For each LOD group it works out
// |view-space z| * f1 / the model's screen size + f2 and steps through the group's thresholds to the last one that
// metric reaches. Scaling f1 by 0.5 makes each switch happen twice as far away (less pop-in), by 2 twice as near
// (simpler meshes sooner, less to draw); 0 keeps the most detailed mesh.
//
// Grass: sub_823BF888 (PC sub_8238BE48) draws the level's grass by tile. Every patch instance has a distance band,
// band b drawn with the patch mesh's level b forced and the last band not drawn. sub_823C1080 (PC sub_8238D650)
// gives each visible patch the last band whose start (floats at tile+0xB0, count at +0xD0, at most 8) its distance
// reaches; sub_823C1300 (PC sub_8238D8C8) stops updating a tile's patches once it is past start[count - 2]. Scaling
// the band starts for those two calls moves the patches and their density switches. "Off" skips the draw function
// altogether, the same path the game takes when a level has no grass tiles (it returns before touching the device).
//
// Both follow the setting live; the parsed scale is cached so the per-model hook takes no lock.

#include <atomic>
#include <bit>
#include <cstring>
#include <string>

#include <rex/ppc/context.h>
#include <rex/ppc/hook.h>
#include <rex/ppc/recompiled_code.h>

#include "guest/guest_address.h"
#include "platform/settings.h"

namespace {

double LodDistanceScale(const std::string& setting) {
  if (setting == "0.5x") return 2.0;
  if (setting == "2x") return 0.5;
  if (setting == "4x") return 0.25;
  if (setting == "Max") return 0.0;
  return 1.0;
}

// 0 = no grass.
float GrassDistanceScale(const std::string& setting) {
  if (setting == "Off") return 0.0f;
  if (setting == "0.5x") return 0.5f;
  if (setting == "2x") return 2.0f;
  if (setting == "4x") return 4.0f;
  if (setting == "8x") return 8.0f;
  return 1.0f;
}

// The setting's scale, read once and then kept up to date by a watch.
template <typename T>
class CachedScale {
 public:
  template <typename Parse>
  CachedScale(rex::Setting<std::string>& setting, Parse parse)
      : value_(parse(setting.Get())),
        watch_(setting.OnChange([this, parse](const std::string& text) {
          value_.store(parse(text), std::memory_order_relaxed);
        })) {
    // Again, now that the watch is in place: a change between the first read and the watch is not lost.
    value_.store(parse(setting.Get()), std::memory_order_relaxed);
  }
  T Get() const { return value_.load(std::memory_order_relaxed); }

 private:
  std::atomic<T> value_;
  rex::ScopeGuard watch_;
};

double LodScale() {
  static CachedScale<double> scale(renut::GetSettings().lod_distance, LodDistanceScale);
  return scale.Get();
}

float GrassScale() {
  static CachedScale<float> scale(renut::GetSettings().grass_distance, GrassDistanceScale);
  return scale.Get();
}

// Grass tile (see the file comment).
constexpr uint32_t kTileBandStarts = 0xB0;
constexpr uint32_t kTileBandCount = 0xD0;
constexpr uint32_t kMaxBands = (kTileBandCount - kTileBandStarts) / 4;

uint32_t LoadU32(uint8_t* base, uint32_t va) {
  uint32_t value;
  std::memcpy(&value, renut::GuestPtr(base, va), sizeof(value));
  return __builtin_bswap32(value);
}

void StoreU32(uint8_t* base, uint32_t va, uint32_t value) {
  value = __builtin_bswap32(value);
  std::memcpy(renut::GuestPtr(base, va), &value, sizeof(value));
}

// Scales a grass tile's band starts while it lives, then puts the game's back.
class ScaledGrassBands {
 public:
  ScaledGrassBands(uint8_t* base, uint32_t tile) : base_(base), tile_(tile) {
    const float scale = GrassScale();
    count_ = LoadU32(base, tile + kTileBandCount);
    if (scale == 1.0f || scale <= 0.0f || count_ < 2 || count_ > kMaxBands) {
      count_ = 0;
      return;
    }
    for (uint32_t i = 0; i < count_; ++i) {
      const uint32_t va = tile + kTileBandStarts + 4 * i;
      saved_[i] = LoadU32(base, va);
      StoreU32(base, va, std::bit_cast<uint32_t>(std::bit_cast<float>(saved_[i]) * scale));
    }
  }
  ~ScaledGrassBands() {
    for (uint32_t i = 0; i < count_; ++i) StoreU32(base_, tile_ + kTileBandStarts + 4 * i, saved_[i]);
  }
  ScaledGrassBands(const ScaledGrassBands&) = delete;
  ScaledGrassBands& operator=(const ScaledGrassBands&) = delete;

 private:
  uint8_t* base_;
  uint32_t tile_;
  uint32_t count_ = 0;
  uint32_t saved_[kMaxBands] = {};
};

}  // namespace

// BOOL sub_82B67FE0(model, instance, view, ..., double distance_scale, double bias) (PC sub_82BC3F98).
extern "C" void __imp__sub_82B67FE0(PPCContext& __restrict, uint8_t*);
REX_HOOK_RAW(sub_82B67FE0) {
  ctx.f1.f64 *= LodScale();
  __imp__sub_82B67FE0(ctx, base);
}

// void sub_823BF888(grass, device, ...) (PC sub_8238BE48): draws the level's grass.
extern "C" void __imp__sub_823BF888(PPCContext& __restrict, uint8_t*);
REX_HOOK_RAW(sub_823BF888) {
  if (GrassScale() <= 0.0f) return;
  __imp__sub_823BF888(ctx, base);
}

// void sub_823C1080(tile, view, ...; v1 = camera position) (PC sub_8238D650): the patch bands.
extern "C" void __imp__sub_823C1080(PPCContext& __restrict, uint8_t*);
REX_HOOK_RAW(sub_823C1080) {
  ScaledGrassBands scaled(base, ctx.r3.u32);
  __imp__sub_823C1080(ctx, base);
}

// void sub_823C1300(tile, frustum; v1 = camera position) (PC sub_8238D8C8): patch visibility.
extern "C" void __imp__sub_823C1300(PPCContext& __restrict, uint8_t*);
REX_HOOK_RAW(sub_823C1300) {
  ScaledGrassBands scaled(base, ctx.r3.u32);
  __imp__sub_823C1300(ctx, base);
}
