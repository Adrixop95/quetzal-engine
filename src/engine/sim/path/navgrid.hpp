// Navigation grid: the 48 px tile map with per-class passability, plus dynamic footprints (buildings).
// Terrain bytes are the original .dat passability map: 0 = blocked for everyone, 1 = blocked for large units only,
// 2 = open (verified in WaveSearch layer construction, docs/rules_movement.md).
#pragma once
#include <array>
#include <memory>
#include <vector>
#include "fixed.hpp"

namespace aztec::path {

enum class MoveClass : u8 { Small = 0, Large = 1, Water = 2 };   // Small/Large: original wave classes 1/0; Water: engine fallback
struct FieldCache;

class NavGrid {
 public:
  NavGrid() = default;
  NavGrid(int w, int h) { reset(w, h); }
  void reset(int w, int h) { changed(); w_ = w; h_ = h; terrain_.assign((size_t)w * h, 2); dyn_.assign((size_t)w * h, 0); }
  int width() const { return w_; }
  int height() const { return h_; }
  bool in_bounds(int x, int y) const { return x >= 0 && y >= 0 && x < w_ && y < h_; }
  u8 terrain(int x, int y) const { return terrain_[(size_t)y * w_ + x]; }
  void set_terrain(int x, int y, u8 v) { changed(); terrain_[(size_t)y * w_ + x] = v; }
  void load_dat(int w, int h, const u8* bytes) { reset(w, h); for (size_t i = 0; i < (size_t)w * h; ++i) terrain_[i] = bytes[i]; }
  // Dynamic blockers (building footprints): reference counted so overlapping footprints work.
  void add_block(int x, int y, int w, int h, int delta);
  bool blocked(int x, int y, MoveClass c) const {
    if (!in_bounds(x, y)) return true;
    size_t i = (size_t)y * w_ + x;
    if (dyn_[i]) return true;
    if (c == MoveClass::Water) return terrain_[i] != 0; // G: DAT zero also includes walls
    return c == MoveClass::Small ? terrain_[i] < 1 : terrain_[i] < 2;
  }
  // Wall proximity: true when any 8-neighbour is blocked (used as a path cost penalty so routes keep off walls).
  bool near_wall(int x, int y, MoveClass c) const;
  u32 version() const { return version_; }
  u64 state_hash() const;
  u64 passability_hash() const;
  size_t integration_cache_bytes() const;
  size_t integration_cache_size() const;
  // Pure-query snapshots omit derived region/hash caches.
  NavGrid query_snapshot() const {
    NavGrid copy;
    copy.w_ = w_; copy.h_ = h_; copy.version_ = version_;
    copy.terrain_ = terrain_; copy.dyn_ = dyn_;
    copy.query_identity_ = query_identity_;
    return copy;
  }
  bool same_query_state(const NavGrid& other) const {
    return query_identity_ == other.query_identity_ && version_ == other.version_;
  }
  bool same_passability(const NavGrid& other) const {
    if (w_ != other.w_ || h_ != other.h_) return false;
    for (size_t i = 0; i < terrain_.size(); ++i)
      if (passability_cell(i) != other.passability_cell(i)) return false;
    return true;
  }

  // Circle (fixed units) vs blocked tiles: true when a disc of radius r centred at p touches a blocked tile.
  bool disc_hits(Vec2 p, i32 r, MoveClass c) const;
  // Straight segment clear for a disc of radius r? (sampled every <= 16 px)
  bool segment_clear(Vec2 a, Vec2 b, i32 r, MoveClass c) const;
  // Push a disc out of blocked tiles (3x3 neighbourhood, one pass). Returns true if moved.
  bool push_out(Vec2& p, i32 r, MoveClass c) const;
  // Nearest passable tile centre to a tile (spiral); false when none within the map.
  bool nearest_free(int x, int y, MoveClass c, int& ox, int& oy) const;
  // Same reachability as a field rooted at (sx,sy), including blocked-root relocation.
  // Region labels are query caches; they do not participate in simulation hashes.
  bool connected(int sx, int sy, int tx, int ty, MoveClass c, bool diagonal = false) const;
  bool can_enter(int x, int y, MoveClass c, bool occupied, bool margin = false) const {
    return !occupied && !blocked(x, y, c) && (!margin || !near_wall(x, y, c));
  }

 private:
  int w_ = 0, h_ = 0;
  u32 version_ = 0;
  std::vector<u8> terrain_;
  std::vector<u16> dyn_;
  // Copies initially describe identical data. Mutations detach the identity
  // while any copy or query snapshot retains it, preventing address/revision
  // reuse from falsely identifying a different occupancy grid as unchanged.
  std::shared_ptr<const u8> query_identity_ = std::make_shared<const u8>(0);
  void changed() {
    if (query_identity_.use_count() != 1) query_identity_ = std::make_shared<const u8>(0);
    ++version_;
  }
  mutable u32 hash_version_ = 0;
  mutable u64 cached_hash_ = 0;
  mutable u32 passability_version_ = 0;
  mutable u64 cached_passability_hash_ = 0;
  // This encoding preserves blocked() for all three movement classes. Revision
  // numbers and redundant blocker reference counts do not change a pure route.
  u8 passability_cell(size_t i) const { return dyn_[i] ? 3 : (terrain_[i] < 2 ? terrain_[i] : 2); }
  struct Regions {
    u32 version = 0;
    std::vector<u32> labels;
  };
  mutable std::array<Regions, 6> regions_;
  struct WallCache {
    std::shared_ptr<const u8> identity;
    u32 version = 0;
    std::vector<u8> cells;
  };
  mutable std::array<WallCache, 3> walls_;
  mutable std::shared_ptr<FieldCache> fields_;
  friend class FlowField;
};

}  // namespace aztec::path
