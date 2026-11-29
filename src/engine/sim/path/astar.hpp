// Point queries use the original wave for ground and the legacy octile A* for
// water. The historical API name is retained for callers. Group integration is separate.
#pragma once
#include <list>
#include <memory>
#include <vector>
#include "flowfield.hpp"

namespace aztec::path {

struct AStarResult {
  bool found = false;           // false: goal unreachable (path leads to the closest reachable tile instead)
  std::vector<Cell> tiles;      // start .. end (inclusive)
  u32 cost = 0;                 // ground: discovery rounds after the first step; water: legacy 10/14 units
  u32 expanded = 0;
};

// Ground uses the documented fixed costs; wall_penalty applies only to water.
AStarResult astar(const NavGrid& g, MoveClass cls, Cell start, Cell goal, int wall_penalty = 4);
// Explicit legacy query for field comparisons and stable benchmark denominators.
AStarResult legacy_astar(const NavGrid& g, MoveClass cls, Cell start, Cell goal, int wall_penalty = 4,
                         bool exhaustive = false);

// Per-simulation memoization of pure legacy queries, including failed routes.
// Fingerprints accelerate lookup; full grid equality prevents hash collisions
// or equal revision numbers on different occupancy grids from reusing a route.
class RouteCache {
 public:
  RouteCache() = default;
  RouteCache(const RouteCache&) = delete;
  RouteCache& operator=(const RouteCache&) = delete;
  AStarResult query(const NavGrid& grid, MoveClass cls, Cell start, Cell goal, int penalty = 4);
  void clear() { entries_.clear(); bytes_ = 0; }
  size_t bytes() const { return bytes_; }
  size_t size() const { return entries_.size(); }
  static constexpr size_t kByteBudget = 4 * 1024 * 1024;
  static constexpr size_t kEntryBudget = 512;
 private:
  struct Snapshot {
    u64 fingerprint;
    NavGrid grid;
    size_t bytes, entries = 0;
  };
  struct Entry {
    std::shared_ptr<Snapshot> snapshot;
    MoveClass cls;
    Cell start, goal;
    int penalty;
    AStarResult result;
    size_t bytes;
  };
  std::list<Entry> entries_;
  size_t bytes_ = 0;
};
// Remove waypoints that a disc of radius r can skip (straight segment between tile centres is clear). Returns pixel-fixed points.
std::vector<Vec2> smooth_path(const NavGrid& g, MoveClass cls, const std::vector<Cell>& tiles, i32 radius);

}  // namespace aztec::path
